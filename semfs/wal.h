#ifndef SEMFS_WAL_H
#define SEMFS_WAL_H

#include <stdbool.h>

// Before C11 (make STD=-std=c99; gcc < 4.6, Xcode 3): emulate _Static_assert.
// An extern array of size -1 fails to compile; size 1 may be redeclared freely.
#if (!defined(__STDC_VERSION__) || __STDC_VERSION__ < 201112L) && \
    !defined(_Static_assert) // glibc >= 2.16 cdefs.h has its own
#define _Static_assert(cond, msg) extern char sf_static_assert[(cond) ? 1 : -1]
#endif
#include <stddef.h>
#include <stdint.h>

// Largest file value; override at build time (same value on every synced node:
// a peer built smaller rejects bigger records, fail-closed).
#ifndef SF_WAL_VALUE_MAX
#define SF_WAL_VALUE_MAX 65536
#endif
_Static_assert(SF_WAL_VALUE_MAX >= 65536 && SF_WAL_VALUE_MAX <= 16777216,
               "SF_WAL_VALUE_MAX must be 64 KiB..16 MiB");

// Format in heartbeats: a peer with a different format is not synced.
// Records stay v2 until stage 3 bumps the format and the record version.
#ifndef SF_WAL_FORMAT
#define SF_WAL_FORMAT 3
#endif

// v1 header is 28 bytes; v2 and v3 append the stamp (origin, oseq, lamport): 48.
enum {
    SF_WAL_HEADER = 28,
    SF_WAL_HEADER_V2 = 48,
    SF_WAL_KEY_MAX = 1024,
    SF_WAL_RECORD_MAX = SF_WAL_HEADER_V2 + SF_WAL_KEY_MAX + SF_WAL_VALUE_MAX,
    SF_WAL_CURSORS = 16 // sf_wal_read positions kept: sync links + resends
};

enum SfWalOp {
    SF_WAL_PUT = 1,
    SF_WAL_DELETE = 2,
    SF_WAL_NOOP = 3,    // v2: keeps a peer's dot that lost last-writer-wins
    SF_WAL_IDENT = 4,   // v2: this WAL's own origin id (local only)
    SF_WAL_HORIZON = 5, // v2: tombstones stamped <= lamport may be dropped
    SF_WAL_RETIRE = 6   // v2: value = origin u32 + last oseq u64 (BE): that
                        // writer left; it no longer holds back tombstone GC
};

// Dot (origin, oseq) names a write cluster-wide; lamport orders writes per key.
// v1 records read as origin 0, oseq = lamport = seq.
typedef struct {
    uint32_t origin;
    uint64_t oseq, lamport;
} SfStamp;

typedef struct {
    int fd;
    uint64_t next_seq;
    uint64_t valid_end;
    uint64_t synced_end; // valid_end at the last successful sf_wal_sync/open
    uint64_t sync_count; // successful sf_wal_sync calls (tests, benchmarks)
    // Test hooks: -1 off, 0 fails the call, >0 lets that many pass first.
    int fail_sync, fail_append, fail_replace_sync;
    uint64_t read_seq[SF_WAL_CURSORS], read_off[SF_WAL_CURSORS];
    unsigned read_next; // cursor slot to replace when none is behind seq
} SfWal;

typedef bool (*SfWalApply)(void *ctx, unsigned op, uint64_t seq,
                           unsigned version, const SfStamp *stamp,
                           const uint8_t *key, size_t key_len,
                           const uint8_t *value, size_t value_len,
                           uint64_t offset, uint32_t record_len);

uint32_t sf_wal_crc32(const void *data, size_t len);
bool sf_wal_open(SfWal *wal, const char *path, bool create, bool repair_tail);
// stamp NULL writes a v1 record (PUT/DELETE only).
bool sf_wal_append(SfWal *wal, unsigned op, const void *key, size_t key_len,
                   const void *value, size_t value_len, uint64_t *seq_out);
bool sf_wal_append_stamped(SfWal *wal, const SfStamp *stamp, unsigned op,
                           const void *key, size_t key_len, const void *value,
                           size_t value_len, uint64_t *seq_out);
// Same with an explicit record version: 3 keeps the v2 48-byte header with
// version byte 3 and needs a stamp.
bool sf_wal_append_version(SfWal *wal, unsigned version, const SfStamp *stamp,
                           unsigned op, const void *key, size_t key_len,
                           const void *value, size_t value_len,
                           uint64_t *seq_out);
bool sf_wal_scan(SfWal *wal, SfWalApply apply, void *ctx);
bool sf_wal_parse_record(const uint8_t *record, size_t len, unsigned *op_out,
                         uint64_t *seq_out, const uint8_t **key_out,
                         size_t *key_len_out, const uint8_t **value_out,
                         size_t *value_len_out);
// Stamp of a record that sf_wal_parse_record accepted.
void sf_wal_record_stamp(const uint8_t *record, SfStamp *stamp);
bool sf_wal_read(SfWal *wal, uint64_t seq, uint8_t *record, size_t capacity,
                 size_t *record_len);
bool sf_wal_truncate(SfWal *wal, uint64_t seq);
// Compaction: copies the log to path (which must not exist). A v2 PUT or
// DELETE that keep() refuses becomes a NOOP with the same seq and stamp, so
// seqs and dots stay gap-free for peers; everything else is copied as is.
// The copy is fsynced and returned open in out.
typedef bool (*SfWalKeep)(void *ctx, unsigned version,
                          const uint8_t *record, size_t record_len,
                          unsigned op, const SfStamp *stamp,
                          const uint8_t *key, size_t key_len);
bool sf_wal_compact_to(SfWal *wal, const char *path, SfWalKeep keep,
                       void *ctx, SfWal *out);
// Renames out's file (at tmp) over path and continues on it in wal. If the
// rename is done but cannot be made durable, wal refuses later appends.
bool sf_wal_replace(SfWal *wal, SfWal *out, const char *tmp, const char *path);
// After a failed flush wal refuses later appends and syncs until reopened.
bool sf_wal_sync(SfWal *wal);
// fsync that survives power loss: F_FULLFSYNC where it exists (Darwin).
bool sf_wal_durable(int fd);
// fsync the directory holding path, so a newly created entry survives a crash.
bool sf_wal_sync_dir(const char *path);
bool sf_wal_close(SfWal *wal);

#endif
