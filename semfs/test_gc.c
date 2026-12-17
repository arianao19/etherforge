// Tombstone GC under a tiny index (built with -DSF_INDEX_MAX_ENTRIES=8):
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
#include <unistd.h>

_Static_assert(SF_INDEX_MAX_ENTRIES == 8, "build with -DSF_INDEX_MAX_ENTRIES=8");

static SfIndex index_state;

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
    sf_index_init(&index_state);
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
    puts("gc tests passed");
    return 0;
}
