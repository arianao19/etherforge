#ifndef SEMFS_INDEX_H
#define SEMFS_INDEX_H

#include "wal.h"

// Fixed arenas; override at build time, e.g. make CPPFLAGS=-DSF_INDEX_VALUE_BYTES=67108864.
#ifndef SF_INDEX_MAX_ENTRIES
#define SF_INDEX_MAX_ENTRIES 4096
#endif
#ifndef SF_INDEX_KEY_BYTES
#define SF_INDEX_KEY_BYTES 262144
#endif
#ifndef SF_INDEX_VALUE_BYTES
#define SF_INDEX_VALUE_BYTES 4194304
#endif
// Distinct writers (nodes) whose version-vector entries an index tracks.
#ifndef SF_INDEX_ORIGINS_MAX
#define SF_INDEX_ORIGINS_MAX 32
#endif

// Open-addressing hash over slots, load factor <= 1/2.
#define SF_INDEX_HASH_SLOTS (2 * SF_INDEX_MAX_ENTRIES)
_Static_assert(SF_INDEX_VALUE_BYTES >= SF_WAL_VALUE_MAX &&
                   SF_INDEX_KEY_BYTES >= SF_WAL_KEY_MAX &&
                   SF_INDEX_VALUE_BYTES <= UINT32_MAX / 2,
               "index arenas must hold one maximal record");

enum {
    SF_INDEX_FILE = 0,
    SF_INDEX_DIR = 1
};

// A dead slot is a tombstone: its stamp still decides last-writer-wins.
typedef struct {
    uint32_t key_off, key_len;
    uint32_t val_off, val_len;
    uint32_t origin;  // stamp of the record that last set this key
    uint64_t lamport;
    bool live;
} SfIndexSlot;

typedef struct {
    SfIndexSlot slots[SF_INDEX_MAX_ENTRIES];
    uint32_t hash[SF_INDEX_HASH_SLOTS]; // slot number + 1; 0 = empty
    uint8_t keys[SF_INDEX_KEY_BYTES];
    uint8_t values[SF_INDEX_VALUE_BYTES];
    uint32_t key_used, value_used, entry_count;
    uint64_t value_bytes; // live value bytes, kept in step: O(1) value check
    uint64_t last_seq;
    // Replication state, rebuilt from the WAL on load.
    uint32_t self;                            // own origin id (IDENT record)
    uint64_t lamport;                         // max stamp seen
    uint32_t origin_count;
    uint32_t origins[SF_INDEX_ORIGINS_MAX];   // version vector: per origin,
    uint64_t vv[SF_INDEX_ORIGINS_MAX];        // highest contiguous oseq
    uint64_t retired[SF_INDEX_ORIGINS_MAX];   // 0 active, else last oseq + 1
    uint64_t gc_horizon;   // tombstones stamped <= this may be dropped
    uint64_t gc_candidate; // horizon to log before the next compaction
    uint64_t gc_watermark; // highest stamp of a dropped tombstone
    bool frozen;           // refuse local writes (node not yet synced)
} SfIndex;

enum SfIndexRemote {
    SF_INDEX_REMOTE_APPLIED,
    SF_INDEX_REMOTE_DUPLICATE,
    SF_INDEX_REMOTE_REJECTED
};

typedef struct {
    const uint8_t *name;
    size_t name_len;
    unsigned type;
} SfIndexEntry;

typedef struct {
    const uint8_t *bytes;
    size_t len;
} SfIndexRef;

void sf_index_init(SfIndex *index);
bool sf_index_apply(void *ctx, unsigned op, uint64_t seq,
                    const SfStamp *stamp, const uint8_t *key, size_t key_len,
                    const uint8_t *value, size_t value_len);
bool sf_index_load(SfIndex *index, SfWal *wal);
// Rewrites the log at path without the data of writes that no longer show
// (see sf_wal_compact_to), checks that the copy loads to this same index,
// then puts it in place. False with the old log untouched, except when the
// rename could not be made durable: then wal refuses further appends.
bool sf_index_compact(SfIndex *index, SfWal *wal, const char *path);
bool sf_index_can_apply(const SfIndex *index, unsigned op, const uint8_t *key,
                        size_t key_len, size_t value_len);
bool sf_index_commit(SfIndex *index, SfWal *wal, unsigned op,
                     const uint8_t *key, size_t key_len, const uint8_t *value,
                     size_t value_len, uint64_t *seq_out);
// Merge a peer's WAL record (any origin): duplicates by dot are skipped; a
// record losing last-writer-wins on (lamport, origin) is kept as a NOOP so
// the version vector stays contiguous. Not fsynced.
enum SfIndexRemote sf_index_commit_remote(SfIndex *index, SfWal *wal,
                                          const uint8_t *record, size_t len);
uint64_t sf_index_vv(const SfIndex *index, uint32_t origin);
// True if origin was retired; *last is its final accepted oseq.
bool sf_index_retired(const SfIndex *index, uint32_t origin, uint64_t *last);
// Operator action for a writer that is gone for good: logs and replicates a
// RETIRE record with origin's write count here (concurrent ones keep the
// highest). Once a node holds that many, origin stops holding back tombstone
// GC; later records from it are refused only if stamped below a dropped
// tombstone. The retired node refuses local writes; it rejoins with a new WAL.
// Run on a caught-up node (same `--members` write count everywhere).
bool sf_index_retire(SfIndex *index, SfWal *wal, uint32_t origin,
                     uint64_t *seq_out);
// Give this WAL its origin id now (IDENT record) if it has none yet.
bool sf_index_ensure_self(SfIndex *index, SfWal *wal);
bool sf_index_write(SfIndex *index, SfWal *wal, const char *path,
                    uint64_t offset, const void *data, size_t len,
                    uint64_t *seq_out);
bool sf_index_truncate(SfIndex *index, SfWal *wal, const char *path,
                       uint64_t size, uint64_t *seq_out);
// Explicit create (fails if the path exists), remove (directories must be
// empty) and rename (files and empty directories; non-empty -> *busy_dir).
bool sf_index_create(SfIndex *index, SfWal *wal, const char *path, bool dir,
                     uint64_t *seq_out);
bool sf_index_remove(SfIndex *index, SfWal *wal, const char *path,
                     uint64_t *seq_out);
bool sf_index_rename(SfIndex *index, SfWal *wal, const char *from,
                     const char *to, bool *busy_dir, uint64_t *seq_out);
// The checks sf_index_rename makes before its first write; writes nothing.
bool sf_index_rename_ok(SfIndex *index, const char *from, const char *to,
                        bool *busy_dir);
bool sf_index_lookup(const SfIndex *index, const char *path,
                     const uint8_t **value, size_t *value_len);
bool sf_index_exists(const SfIndex *index, const char *path, bool *is_dir);
// Highest Lamport stamp on path and everything below it, live or deleted: it
// moves whenever that entry or its subtree changes (NFS mtime). 0 if none.
uint64_t sf_index_stamp(const SfIndex *index, const char *path);
bool sf_index_list(const SfIndex *index, const char *dir,
                   SfIndexEntry *entries, size_t capacity, size_t *count);
bool sf_index_tags(const SfIndex *index, const char *path,
                   SfIndexRef *tags, size_t capacity, size_t *count);
bool sf_index_edges(const SfIndex *index, const char *from,
                    SfIndexRef *targets, size_t capacity, size_t *count);
bool sf_index_backlinks(const SfIndex *index, const char *to,
                        SfIndexRef *sources, size_t capacity, size_t *count);

#endif
