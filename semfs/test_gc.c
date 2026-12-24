// Tombstone GC under a tiny index (8 slots):
// tombstones are kept until a horizon covers them, the horizon is logged in
// the WAL before compaction uses it, replay repeats the same drops, and an
// unknown writer stamped under a dropped tombstone is refused.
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

static SfIndex index_state;

enum { GC_SLOTS = 8, GC_KEYS = 256 };
#define GC_CAP ((uint64_t)GC_SLOTS * sizeof(SfIndexSlot) + \
                (uint64_t)(2 * GC_SLOTS) * sizeof(uint32_t) + GC_KEYS + \
                (uint64_t)(2 * GC_SLOTS) * sizeof(SfHead) + \
                (uint64_t)64 * sizeof(uint64_t))

static void init_small(void)
{
    sf_index_init_mem(&index_state, GC_CAP);
}

static bool put(SfWal *wal, const char *path)
{
    return sf_index_write(&index_state, wal, path, 0, "v", 1, NULL);
}

static bool present(const char *path)
{
    const uint8_t *value = NULL;
    size_t len = 0;
    return sf_index_lookup(&index_state, path, &value, &len);
}

static size_t tag_count(const char *path)
{
    size_t count = 0, len = strlen(path);
    for (uint32_t i = 0; i < index_state.entry_count; i++) {
        const SfIndexSlot *slot = &index_state.slots[i];
        const uint8_t *key = index_state.keys + slot->key_off;
        count += slot->live && key[0] == 't' && slot->key_len > len + 2 &&
                 !memcmp(key + 1, path, len + 1);
    }
    return count;
}

static void open_replicated(SfWal *wal, char *path)
{
    strcpy(path, "/tmp/semfs-gc3-XXXXXX");
    int fd = mkstemp(path);
    assert(fd >= 0 && close(fd) == 0 && unlink(path) == 0);
    assert(sf_wal_open(wal, path, true, true));
    init_small();
    SfStamp ident = {55, 0, 0};
    assert(sf_wal_append_stamped(wal, &ident, SF_WAL_IDENT, NULL, 0, NULL, 0,
                                 NULL));
    assert(sf_index_load(&index_state, wal));
    index_state.gc_candidate = 0; // peers have acked nothing yet
}

static bool put_v2_path(SfWal *wal, const char *path)
{
    uint8_t key[SF_WAL_KEY_MAX];
    size_t len = strlen(path);
    key[0] = 'p';
    memcpy(key + 1, path, len);
    return sf_index_commit(&index_state, wal, SF_WAL_PUT, key, len + 1,
                           (const uint8_t *)"v", 1, NULL);
}

// A rename adds a key and its old one stays as a tombstone. Short of slots it
// must fail before writing anything. Tags of older versions take slots, stay
// where they are and survive a reload.
static void test_rename_full(void)
{
    char path[32];
    SfWal wal;
    open_replicated(&wal, path);
    static const uint8_t tag_x[] = "t/a\0x", tag_y[] = "t/a\0y";
    assert(put(&wal, "/a"));
    assert(sf_index_commit(&index_state, &wal, SF_WAL_PUT, tag_x,
                           sizeof tag_x - 1, NULL, 0, NULL));
    assert(sf_index_commit(&index_state, &wal, SF_WAL_PUT, tag_y,
                           sizeof tag_y - 1, NULL, 0, NULL));
    assert(put(&wal, "/o1") && put(&wal, "/o2") && put(&wal, "/o3") &&
           put(&wal, "/o4") && put(&wal, "/o5"));
    uint64_t tip = wal.next_seq;
    assert(!sf_index_rename(&index_state, &wal, "/a", "/b", NULL, NULL));
    assert(wal.next_seq == tip && present("/a") && !present("/b") &&
           tag_count("/a") == 2 && tag_count("/b") == 0);
    // Once the peers have seen the removes, their tombstones make room.
    assert(sf_index_remove(&index_state, &wal, "/o1", NULL) &&
           sf_index_remove(&index_state, &wal, "/o2", NULL) &&
           sf_index_remove(&index_state, &wal, "/o3", NULL));
    index_state.gc_candidate = index_state.lamport;
    assert(sf_index_rename(&index_state, &wal, "/a", "/b", NULL, NULL));
    assert(!present("/a") && present("/b") && tag_count("/a") == 2 &&
           tag_count("/b") == 0);
    uint32_t entries = index_state.entry_count;
    assert(sf_wal_close(&wal) && sf_wal_open(&wal, path, false, false));
    assert(sf_index_load(&index_state, &wal));
    assert(index_state.entry_count == entries && present("/b") &&
           tag_count("/a") == 2 && !present("/a"));
    assert(sf_wal_close(&wal) && unlink(path) == 0);
}

// A peer's delete of a key we never saw must keep a tombstone (it may still
// win). With every slot holding a live key it is refused, and nothing is
// logged, so the peer resends it once there is room.
static void test_remote_delete_full(void)
{
    char path[32];
    SfWal wal;
    open_replicated(&wal, path);
    char name[16];
    for (unsigned i = 0; i < GC_SLOTS; i++) {
        snprintf(name, sizeof name, "/f%u", i);
        assert(put_v2_path(&wal, name));
    }
    assert(!put(&wal, "/one-more"));
    char other_path[] = "/tmp/semfs-gc4-XXXXXX";
    int fd = mkstemp(other_path);
    assert(fd >= 0 && close(fd) == 0 && unlink(other_path) == 0);
    SfWal other;
    assert(sf_wal_open(&other, other_path, true, true));
    SfStamp stamp = {66, 1, index_state.lamport + 1};
    assert(sf_wal_append_stamped(&other, &stamp, SF_WAL_DELETE, "p/zz", 4,
                                 NULL, 0, NULL));
    static uint8_t record[SF_WAL_RECORD_MAX];
    size_t len = 0;
    assert(sf_wal_read(&other, 1, record, sizeof record, &len));
    uint64_t tip = wal.next_seq;
    assert(sf_index_commit_remote(&index_state, &wal, record, len) ==
           SF_INDEX_REMOTE_REJECTED);
    assert(wal.next_seq == tip && sf_index_vv(&index_state, 66) == 0);
    // A delete of a key we hold needs no new slot.
    stamp.lamport = index_state.lamport + 1;
    assert(sf_wal_truncate(&other, 1));
    assert(sf_wal_append_stamped(&other, &stamp, SF_WAL_DELETE, "p/f0", 4,
                                 NULL, 0, NULL));
    assert(sf_wal_read(&other, 1, record, sizeof record, &len));
    assert(sf_index_commit_remote(&index_state, &wal, record, len) ==
           SF_INDEX_REMOTE_APPLIED);
    assert(!present("/f0") && sf_index_vv(&index_state, 66) == 1);
    // A damaged record is refused before it can touch the WAL.
    record[len - 1] ^= 1;
    tip = wal.next_seq;
    assert(sf_index_commit_remote(&index_state, &wal, record, len) ==
           SF_INDEX_REMOTE_REJECTED && wal.next_seq == tip);
    assert(sf_wal_close(&other) && unlink(other_path) == 0);
    assert(sf_wal_close(&wal) && unlink(path) == 0);
}

// A peer's delete stamped under the logged horizon arrives after it: the
// live index keeps a tombstone GC may already drop, while replay of the
// compacted log (the key's PUT now a NOOP) never stores it. Compaction must
// not count that difference against the copy.
static void test_compact_droppable(void)
{
    char path[32];
    SfWal wal;
    open_replicated(&wal, path);
    char other_path[] = "/tmp/semfs-gc5-XXXXXX";
    int fd = mkstemp(other_path);
    assert(fd >= 0 && close(fd) == 0 && unlink(other_path) == 0);
    SfWal other;
    assert(sf_wal_open(&other, other_path, true, true));
    SfStamp put_k = {88, 1, 1}, delete_k = {88, 2, 2};
    assert(sf_wal_append_stamped(&other, &put_k, SF_WAL_PUT, "p/k", 3, "k", 1,
                                 NULL));
    assert(sf_wal_append_stamped(&other, &delete_k, SF_WAL_DELETE, "p/k", 3,
                                 NULL, 0, NULL));
    static uint8_t record[SF_WAL_RECORD_MAX];
    size_t len = 0;
    assert(sf_wal_read(&other, 1, record, sizeof record, &len));
    assert(sf_index_commit_remote(&index_state, &wal, record, len) ==
           SF_INDEX_REMOTE_APPLIED);
    char name[16];
    for (unsigned i = 0; i < 6; i++) {
        snprintf(name, sizeof name, "/t%u", i);
        assert(put(&wal, name));
    }
    for (unsigned i = 0; i < 6; i++) {
        snprintf(name, sizeof name, "/t%u", i);
        assert(sf_index_remove(&index_state, &wal, name, NULL));
    }
    assert(put(&wal, "/u0")); // 8 slots
    index_state.gc_candidate = index_state.lamport;
    assert(put(&wal, "/u1")); // HORIZON, then the six tombstones go
    uint64_t horizon = index_state.gc_horizon;
    assert(horizon > delete_k.lamport && index_state.entry_count == 3);
    assert(sf_wal_read(&other, 2, record, sizeof record, &len));
    assert(sf_index_commit_remote(&index_state, &wal, record, len) ==
           SF_INDEX_REMOTE_APPLIED);
    assert(!present("/k") && index_state.entry_count == 3);
    assert(sf_index_compact(&index_state, &wal, path));
    assert(sf_wal_close(&wal) && sf_wal_open(&wal, path, false, true));
    assert(sf_index_load(&index_state, &wal));
    assert(!present("/k") && present("/u0") && present("/u1") &&
           index_state.gc_horizon == horizon &&
           sf_index_vv(&index_state, 88) == 2);
    assert(sf_wal_close(&other) && unlink(other_path) == 0);
    assert(sf_wal_close(&wal) && unlink(path) == 0);
}

// Names that come and go leave only tombstones GC may drop: the index never
// fills up, whichever array runs out of room first.
static void test_churn(void)
{
    for (uint64_t cap = 1 << 20; cap <= 3 << 19; cap += 1 << 17) {
        char path[] = "/tmp/semfs-gc6-XXXXXX";
        int fd = mkstemp(path);
        assert(fd >= 0 && close(fd) == 0 && unlink(path) == 0);
        SfWal wal;
        assert(sf_wal_open(&wal, path, true, true));
        sf_index_init_mem(&index_state, cap);
        assert(sf_index_load(&index_state, &wal));
        for (unsigned i = 0; i < 12000; i++) {
            char key[16];
            size_t len = (size_t)snprintf(key, sizeof key, "p/f%u", i);
            assert(sf_index_commit(&index_state, &wal, SF_WAL_PUT,
                                   (const uint8_t *)key, len,
                                   (const uint8_t *)"v", 1, NULL) &&
                   sf_index_commit(&index_state, &wal, SF_WAL_DELETE,
                                   (const uint8_t *)key, len, NULL, 0, NULL));
        }
        assert(sf_index_load(&index_state, &wal) && put(&wal, "/last"));
        assert(sf_index_compact(&index_state, &wal, path) &&
               present("/last") && !present("/f0"));
        sf_index_free(&index_state);
        assert(sf_wal_close(&wal) && unlink(path) == 0);
    }
}

// The highest tombstone GC dropped was a rename's, or its name is in use
// again: the compacted log must still replay to the same index.
static void test_compact_reused_name(void)
{
    for (unsigned rename = 0; rename < 2; rename++) {
        char path[32], name[16];
        SfWal wal;
        open_replicated(&wal, path);
        index_state.gc_candidate = UINT64_MAX;
        for (unsigned i = 0; i < (rename ? 5u : 8u); i++) {
            snprintf(name, sizeof name, "/t%u", i);
            assert(put(&wal, name) &&
                   sf_index_remove(&index_state, &wal, name, NULL));
        }
        if (rename)
            assert(put(&wal, "/a") &&
                   sf_index_rename(&index_state, &wal, "/a", "/b", NULL,
                                   NULL) &&
                   put(&wal, "/b") && put(&wal, "/c") && put(&wal, "/e"));
        else
            assert(put(&wal, "/u") && put(&wal, "/t7"));
        assert(index_state.gc_horizon);
        for (unsigned pass = 0; pass < 2; pass++)
            assert(sf_index_compact(&index_state, &wal, path));
        assert(present(rename ? "/b" : "/t7") && !present("/a") &&
               !present("/t0"));
        assert(sf_wal_close(&wal) && unlink(path) == 0);
    }
}

// A peer's rename needs two new slots and one is left. It is refused before
// it reaches the log, and a node still catching up stays read-only.
static void test_remote_rename_full(void)
{
    char path[32], peer_path[] = "/tmp/semfs-gc7-XXXXXX", name[16];
    static uint8_t record[SF_WAL_RECORD_MAX];
    size_t len = 0;
    SfWal wal, peer;
    int fd = mkstemp(peer_path);
    assert(fd >= 0 && close(fd) == 0 && unlink(peer_path) == 0);
    assert(sf_wal_open(&peer, peer_path, true, true));
    open_replicated(&wal, path);
    for (unsigned i = 0; i < GC_SLOTS - 1; i++) {
        snprintf(name, sizeof name, "/k%u", i);
        assert(put_v2_path(&wal, name));
    }
    // An unused name in the peer's history: a NOOP here, no slot.
    SfStamp gone = {66, 1, 1}, moved = {66, 2, index_state.lamport + 1};
    assert(sf_wal_append_version(&peer, 3, &gone, SF_WAL_NOOP, NULL, 0, NULL,
                                 0, NULL));
    uint8_t value[SF_VERSION_HEAD + 1 + SF_RENAME_KILL_FIXED + 2] = {0};
    value[16] = SF_VERSION_FLAG_RENAME | SF_VERSION_FLAG_NEW;
    uint8_t *kill = value + SF_VERSION_HEAD;
    kill[0] = 1;
    kill[1] = 'p';
    kill[3] = 2;
    memcpy(kill + 4, "/a", 2);
    kill[9] = 66;
    kill[17] = 1;
    kill[25] = 1;
    assert(sf_wal_append_version(&peer, 3, &moved, SF_WAL_PUT, "p/b", 3, value,
                                 sizeof value, NULL));
    assert(sf_wal_read(&peer, 1, record, sizeof record, &len));
    assert(sf_index_commit_remote(&index_state, &wal, record, len) ==
           SF_INDEX_REMOTE_APPLIED);
    index_state.frozen = true;
    uint64_t tip = wal.next_seq;
    assert(sf_wal_read(&peer, 2, record, sizeof record, &len));
    assert(sf_index_commit_remote(&index_state, &wal, record, len) ==
           SF_INDEX_REMOTE_REJECTED);
    assert(wal.next_seq == tip && index_state.frozen &&
           index_state.entry_count == GC_SLOTS - 1);
    assert(sf_wal_close(&peer) && unlink(peer_path) == 0);
    assert(sf_wal_close(&wal) && unlink(path) == 0);
}

int main(void)
{
    char path[] = "/tmp/semfs-gc-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0 && close(fd) == 0 && unlink(path) == 0);
    SfWal wal;
    assert(sf_wal_open(&wal, path, true, true));
    SfStamp ident = {77, 0, 0};
    assert(sf_wal_append_stamped(&wal, &ident, SF_WAL_IDENT, NULL, 0, NULL, 0,
                                 NULL));
    init_small();
    assert(sf_index_load(&index_state, &wal));
    index_state.gc_candidate = 0; // replicated mode: nothing provably stable

    char name[16];
    for (unsigned i = 0; i < 6; i++) {
        snprintf(name, sizeof name, "/t%u", i);
        assert(put(&wal, name));
    }
    uint64_t third_delete = 0;
    for (unsigned i = 0; i < 6; i++) {
        snprintf(name, sizeof name, "/t%u", i);
        assert(sf_index_remove(&index_state, &wal, name, NULL));
        if (i == 2)
            third_delete = index_state.lamport;
    }
    assert(put(&wal, "/u0") && put(&wal, "/u1")); // 8 slots: 6 tombstones
    // Full of tombstones that may still win: a new key is refused, not lost.
    assert(!put(&wal, "/u2"));
    assert(index_state.entry_count == 8 && index_state.gc_watermark == 0);

    // Horizon covers the first three deletes: exactly those are dropped.
    index_state.gc_candidate = third_delete;
    uint64_t before = wal.next_seq;
    assert(put(&wal, "/u2"));
    assert(wal.next_seq == before + 2); // HORIZON record, then the write
    assert(index_state.gc_horizon == third_delete &&
           index_state.gc_watermark == third_delete);
    assert(index_state.entry_count == 6); // 3 tombstones + u0 u1 u2

    // Replay drops the same tombstones at the same point.
    SfIndex live = index_state;
    assert(sf_wal_close(&wal) && sf_wal_open(&wal, path, false, true));
    assert(sf_index_load(&index_state, &wal));
    assert(index_state.entry_count == live.entry_count &&
           index_state.gc_horizon == live.gc_horizon &&
           index_state.gc_watermark == live.gc_watermark &&
           index_state.lamport == live.lamport);
    assert(present("/u0") && present("/u1") && present("/u2") &&
           !present("/t0") && !present("/t5"));

    // Compaction turns the dropped keys' history into NOOPs, so its replay
    // never fills the slot table; the watermark must come back regardless.
    assert(sf_index_compact(&index_state, &wal, path));
    assert(sf_wal_close(&wal) && sf_wal_open(&wal, path, false, true));
    assert(sf_index_load(&index_state, &wal));
    assert(index_state.gc_watermark == live.gc_watermark &&
           index_state.gc_horizon == live.gc_horizon);
    assert(present("/u0") && present("/u1") && present("/u2") &&
           !present("/t0") && !present("/t5"));

    // An unknown writer stamped under the dropped tombstones could resurrect
    // them: refused. One stamped above the watermark merges normally.
    static uint8_t record[SF_WAL_RECORD_MAX];
    char other_path[] = "/tmp/semfs-gc2-XXXXXX";
    fd = mkstemp(other_path);
    assert(fd >= 0 && close(fd) == 0 && unlink(other_path) == 0);
    SfWal other;
    assert(sf_wal_open(&other, other_path, true, true));
    uint8_t key[] = "p/t0";
    SfStamp low = {88, 1, 1}, high = {99, 1, live.lamport + 1};
    assert(sf_wal_append_stamped(&other, &low, SF_WAL_PUT, key, 4, "z", 1,
                                 NULL));
    assert(sf_wal_append_stamped(&other, &high, SF_WAL_PUT, key, 4, "h", 1,
                                 NULL));
    size_t len = 0;
    index_state.gc_candidate = 0;
    assert(sf_wal_read(&other, 1, record, sizeof record, &len));
    assert(sf_index_commit_remote(&index_state, &wal, record, len) ==
           SF_INDEX_REMOTE_REJECTED);
    assert(sf_wal_read(&other, 2, record, sizeof record, &len));
    assert(sf_index_commit_remote(&index_state, &wal, record, len) ==
           SF_INDEX_REMOTE_APPLIED);
    assert(present("/t0"));
    assert(sf_wal_close(&other) && unlink(other_path) == 0);

    // Standalone (no peers): every tombstone is collectable at once.
    init_small();
    assert(sf_index_load(&index_state, &wal));
    assert(index_state.gc_candidate == UINT64_MAX);
    for (unsigned i = 0; i < 5; i++) {
        snprintf(name, sizeof name, "/s%u", i);
        assert(put(&wal, name) &&
               sf_index_remove(&index_state, &wal, name, NULL));
    }
    assert(put(&wal, "/after-churn"));
    // The logged horizon never exceeds what exists: a later replicated run
    // must keep tombstones for writes it has not seen yet.
    assert(index_state.gc_horizon <= index_state.lamport);
    sf_index_init(&index_state);
    assert(sf_index_load(&index_state, &wal) &&
           index_state.gc_horizon <= index_state.lamport);

    // Full origin table: a record from one more writer is refused before it
    // reaches the WAL, so the WAL still replays.
    strcpy(other_path, "/tmp/semfs-gc2-XXXXXX");
    fd = mkstemp(other_path);
    assert(fd >= 0 && close(fd) == 0 && unlink(other_path) == 0);
    assert(sf_wal_open(&other, other_path, true, true));
    for (uint32_t o = 1000; index_state.origin_count < SF_INDEX_ORIGINS_MAX + 1;
         o++) {
        SfStamp writer = {o, 1, index_state.lamport + 1};
        uint64_t seq = 0;
        assert(sf_wal_append_stamped(&other, &writer, SF_WAL_NOOP, NULL, 0,
                                     NULL, 0, &seq));
        assert(sf_wal_read(&other, seq, record, sizeof record, &len));
        uint64_t tip = wal.next_seq;
        enum SfIndexRemote r =
            sf_index_commit_remote(&index_state, &wal, record, len);
        if (index_state.origin_count == SF_INDEX_ORIGINS_MAX &&
            r == SF_INDEX_REMOTE_REJECTED) {
            assert(wal.next_seq == tip); // nothing logged
            break;
        }
        assert(r == SF_INDEX_REMOTE_APPLIED);
    }
    assert(index_state.origin_count == SF_INDEX_ORIGINS_MAX);
    assert(sf_wal_close(&other) && unlink(other_path) == 0);
    sf_index_init(&index_state);
    assert(sf_index_load(&index_state, &wal));
    assert(sf_wal_close(&wal) && unlink(path) == 0);
    test_rename_full();
    test_remote_delete_full();
    test_compact_droppable();
    test_churn();
    test_compact_reused_name();
    test_remote_rename_full();
    puts("gc tests passed");
    return 0;
}
