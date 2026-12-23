#ifndef SEMFS_INDEX_H
#define SEMFS_INDEX_H

#include "wal.h"

// Distinct writers (nodes) whose version-vector entries an index tracks.
#ifndef SF_INDEX_ORIGINS_MAX
#define SF_INDEX_ORIGINS_MAX 32
#endif

enum {
    SF_INDEX_FILE = 0,
    SF_INDEX_DIR = 1
};

typedef struct {
    const uint8_t *name;
    size_t name_len;
    unsigned type;
} SfIndexEntry;

// A version header in a v3 commit: size u64, mtime u64, has_base u8,
// depth u8, optional base stamp (20 bytes), then inline bytes or ids.
enum {
    SF_VERSION_HEAD = 18,
    SF_VERSION_BASE = 20,
    SF_VERSION_LEGACY = 20,
    SF_VERSION_GENERATION = 20,
    SF_VERSION_FLAG_BASE = 1,
    SF_VERSION_FLAG_LEGACY = 2,
    SF_VERSION_FLAG_RENAME = 4,
    SF_VERSION_FLAG_NEW = 8,
    SF_VERSION_FLAG_GENERATION = 16,
    SF_RENAME_KILLS_MAX = 2,
    SF_RENAME_KILL_FIXED = 23, // kind u8, path len u16, base stamp
    SF_VERSION_RENAME_MAX =
        1 + SF_RENAME_KILLS_MAX * (SF_RENAME_KILL_FIXED + SF_WAL_KEY_MAX - 1),
    SF_VERSION_HEAD_MAX =
        SF_VERSION_HEAD + SF_VERSION_BASE + SF_VERSION_LEGACY +
        SF_VERSION_GENERATION + SF_VERSION_RENAME_MAX,
    SF_DEPTH_MAX = 3,
    SF_CHUNK_SIZE = 65536,
    SF_PAGE_IDS = 1024,
    SF_FILE_MAX_SHIFT = 46
};
// Largest inline (depth 0) file: a full record minus the largest header.
#define SF_INLINE_MAX (SF_WAL_VALUE_MAX - SF_VERSION_HEAD_MAX)
#define SF_FILE_MAX (UINT64_C(1) << SF_FILE_MAX_SHIFT)
_Static_assert(SF_WAL_VALUE_MAX >= SF_CHUNK_SIZE,
               "a record must hold a whole chunk");

// One version head of a path. Dots (origin, oseq) are unique cluster-wide.
typedef struct {
    SfStamp stamp;
    uint64_t rec_off;
    uint32_t rec_len, val_len;
    uint64_t size, mtime;
    uint8_t kind; // record version: 2 (legacy) or 3 (commit/delete)
    bool live;    // false: tombstone
} SfHead;

// A dead slot is a tombstone: its stamp still decides last-writer-wins.
// Values live only in the WAL: each head keeps its record offset and length.
// The mirror fields hold the main head (highest live head, else the highest
// tombstone) for the common code paths.
typedef struct {
    uint32_t key_off, key_len;
    SfHead *heads;
    uint32_t head_count, head_cap;
    uint64_t rec_off;
    uint32_t rec_len, val_len;
    uint64_t size, mtime, oseq;
    uint32_t origin;  // stamp of the main head
    uint64_t lamport;
    uint8_t kind;
    bool live;
    bool has_v2_kill;
    SfStamp v2_kill; // highest v2 base stamp a v3 record replaced
    bool has_generation;
    SfStamp generation; // last namespace identity change (files, dirs)
    uint64_t alias; // token the renamed head had as a conflict name, or 0
} SfIndexSlot;

struct SfSession;
struct SfIndex {
    uint32_t magic;
    SfIndexSlot *slots;
    uint32_t *hash; // slot number + 1; 0 = empty
    uint8_t *keys;
    uint8_t *read_buf; // one record, for lookups and reads
    SfIndexEntry *list; // scratch for sf_index_list_scratch
    SfIndexEntry *list_stage; // staging for sorting and de-duplicating
    char *derived; // scratch for derived conflict names
    uint32_t derived_cap, derived_used;
    struct SfSession *sessions; // uncommitted staged writes per path
    uint32_t slot_cap, hash_cap, key_cap;
    uint32_t key_used, entry_count, list_cap, stage_cap;
    uint64_t mem_cap, mem_used;
    int alloc_fail_at; // test hook: fail the nth allocation, -1 off
    uint64_t session_clock;
    SfWal *wal;
    uint64_t last_seq;
    // Replication state, rebuilt from the WAL on load.
    uint32_t self;                            // own origin id (IDENT record)
    uint64_t lamport;                         // max stamp seen
    uint32_t origin_count;
    uint32_t origins[SF_INDEX_ORIGINS_MAX];   // version vector: per origin,
    uint64_t vv[SF_INDEX_ORIGINS_MAX];        // highest contiguous oseq
    uint64_t retired[SF_INDEX_ORIGINS_MAX];   // 0 active, else last oseq + 1
    uint64_t *dots[SF_INDEX_ORIGINS_MAX];     // per origin: oseq-1 -> WAL
    uint32_t dot_cap[SF_INDEX_ORIGINS_MAX];   // offset | v3 format bit
    uint64_t gc_horizon;   // tombstones stamped <= this may be dropped
    uint64_t gc_candidate; // horizon to log before the next compaction
    uint64_t gc_watermark; // highest stamp of a dropped tombstone
    bool frozen;           // refuse local writes (node not yet synced)
    bool full;             // the last write was refused for lack of memory
};
typedef struct SfIndex SfIndex;

enum SfIndexRemote {
    SF_INDEX_REMOTE_APPLIED,
    SF_INDEX_REMOTE_DUPLICATE,
    SF_INDEX_REMOTE_REJECTED
};

typedef struct {
    const uint8_t *bytes;
    size_t len;
} SfIndexRef;

enum SfIndexRead {
    SF_INDEX_READ_OK = 0,
    SF_INDEX_READ_MISSING = 1,
    SF_INDEX_READ_IO = 2
};

void sf_index_init(SfIndex *index);
// Cap all heap use of index, in bytes; 0 uses the default (25% of RAM,
// at least 64 MiB, at most 1 GiB on 32-bit).
void sf_index_init_mem(SfIndex *index, uint64_t cap);
void sf_index_free(SfIndex *index);
uint64_t sf_index_default_mem(void);
void sf_index_set_alloc_fail(SfIndex *index, int fail_at);
bool sf_index_apply(void *ctx, unsigned op, uint64_t seq, unsigned version,
                    const SfStamp *stamp, const uint8_t *key, size_t key_len,
                    const uint8_t *value, size_t value_len, uint64_t rec_off,
                    uint32_t rec_len);
bool sf_index_load(SfIndex *index, SfWal *wal);
// Rewrites the log at path without the data of writes that no longer show
// (see sf_wal_compact_to), checks that the copy loads to this same index,
// then puts it in place. False with the old log untouched, except when the
// rename could not be made durable: then wal refuses further appends.
bool sf_index_compact(SfIndex *index, SfWal *wal, const char *path);
// Compacts at a verified cut: dead commits and unreachable chunk records
// become NOOPs; reachable chunks and all heads stay. Same checks as compact.
bool sf_index_reclaim(SfIndex *index, SfWal *wal, const char *path);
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
// Sessions: uncommitted writes per path, shared by all local clients.
// Staging never syncs; commit appends one record and flushes once. At most
// SF_SESSIONS (64) are open; opening one more commits the least recently
// used, and an idle session (30 s) commits on tick or at shutdown.
enum { SF_SESSIONS = 64, SF_SESSION_IDLE_MS = 30000 };
bool sf_index_stage_write(SfIndex *index, SfWal *wal, const char *path,
                          uint64_t offset, const void *data, size_t len);
bool sf_index_stage_truncate(SfIndex *index, SfWal *wal, const char *path,
                             uint64_t size);
bool sf_index_session_commit(SfIndex *index, SfWal *wal, const char *path);
bool sf_index_session_dirty(const SfIndex *index, const char *path);
bool sf_index_sessions_active(const SfIndex *index);
bool sf_index_sessions_commit_all(SfIndex *index, SfWal *wal);
bool sf_index_sessions_tick(SfIndex *index, SfWal *wal, uint64_t now_ms);
size_t sf_index_session_count(const SfIndex *index);
uint64_t sf_index_now_ms(void);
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
// Reads a slice of a file's current value straight from the WAL, checking
// the record CRC and key. Returns 0, SF_INDEX_READ_MISSING or IO.
int sf_index_read(const SfIndex *index, const char *path, uint64_t offset,
                  void *buf, size_t len, size_t *got);
// Cached size of a live path, no WAL read.
bool sf_index_size(const SfIndex *index, const char *path, uint64_t *size);
bool sf_index_exists(const SfIndex *index, const char *path, bool *is_dir);
// Stable token for the current object at path (file, directory or visible
// conflict name). Changes on remove, rename-away and replacement.
bool sf_index_generation(const SfIndex *index, const char *path,
                         uint64_t *generation);
// True while generation still names the object at path. Writing to a conflict
// name makes it a real file: the token it had before stays good.
bool sf_index_generation_is(const SfIndex *index, const char *path,
                            uint64_t generation);
// Long NFS handle lookup over live paths and visible derived conflict names.
bool sf_index_find_long_path(const SfIndex *index, uint64_t hash, size_t len,
                             const uint8_t *tail, size_t tail_len, char *out);
// Highest Lamport stamp on path and everything below it, live or deleted: it
// moves whenever that entry or its subtree changes (NFS mtime). 0 if none.
uint64_t sf_index_stamp(const SfIndex *index, const char *path);
// Stored version mtime (Unix seconds) of a file, or 0 if none/legacy.
uint64_t sf_index_mtime(const SfIndex *index, const char *path);
// Enumerates derived conflict names (live heads not shown under the path).
typedef void (*SfConflictFn)(void *ctx, const char *derived, const char *path,
                             bool hidden, uint32_t origin, uint64_t oseq,
                             uint64_t mtime);
bool sf_index_conflicts(const SfIndex *index, SfConflictFn emit, void *ctx);
bool sf_index_list(const SfIndex *index, const char *dir,
                   SfIndexEntry *entries, size_t capacity, size_t *count);
// Listing into a buffer owned by the index, valid until its next call.
bool sf_index_list_scratch(SfIndex *index, const char *dir, size_t *count);
bool sf_index_tags(const SfIndex *index, const char *path,
                   SfIndexRef *tags, size_t capacity, size_t *count);
bool sf_index_edges(const SfIndex *index, const char *from,
                    SfIndexRef *targets, size_t capacity, size_t *count);
bool sf_index_backlinks(const SfIndex *index, const char *to,
                        SfIndexRef *sources, size_t capacity, size_t *count);

#endif
