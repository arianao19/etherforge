#define _POSIX_C_SOURCE 200809L
#include "index.h"

#include <errno.h>
#include <fcntl.h>
#include <time.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include "os.h"
#else
#include <unistd.h>
#endif

static bool valid_path(const uint8_t *path, size_t len)
{
    if (!path || !len || path[0] != '/')
        return false;
    if (len == 1)
        return true;
    if (path[len - 1] == '/')
        return false;
    size_t start = 1;
    for (size_t i = 1; i <= len; i++) {
        if (i == len || path[i] == '/') {
            size_t part = i - start;
            if (!part)
                return false;
            if ((part == 1 && path[start] == '.') ||
                (part == 2 && path[start] == '.' && path[start + 1] == '.'))
                return false;
            start = i + 1;
        } else if (!path[i]) {
            return false;
        }
    }
    return true;
}

static bool parse_edge(const uint8_t *key, size_t key_len,
                       const uint8_t **from, size_t *from_len,
                       const uint8_t **to, size_t *to_len)
{
    if (!key || key_len < 2 || key[0] != 'e')
        return false;
    const uint8_t *body = key + 1;
    size_t len = key_len - 1;
    const uint8_t *separator = memchr(body, 0, len);
    if (!separator)
        return false;
    size_t first = (size_t)(separator - body);
    const uint8_t *second = separator + 1;
    size_t second_len = len - first - 1;
    if (!valid_path(body, first) || !valid_path(second, second_len))
        return false;
    if (from) {
        *from = body;
        *from_len = first;
    }
    if (to) {
        *to = second;
        *to_len = second_len;
    }
    return true;
}

static bool parse_tag(const uint8_t *key, size_t key_len,
                      const uint8_t **path, size_t *path_len,
                      const uint8_t **tag, size_t *tag_len)
{
    if (!key || key_len < 2 || key[0] != 't')
        return false;
    const uint8_t *body = key + 1;
    size_t len = key_len - 1;
    const uint8_t *separator = memchr(body, 0, len);
    if (!separator)
        return false;
    size_t first = (size_t)(separator - body);
    const uint8_t *second = separator + 1;
    size_t second_len = len - first - 1;
    if (!valid_path(body, first) || !second_len ||
        memchr(second, 0, second_len))
        return false;
    if (path) {
        *path = body;
        *path_len = first;
    }
    if (tag) {
        *tag = second;
        *tag_len = second_len;
    }
    return true;
}

static bool valid_key(const uint8_t *key, size_t key_len)
{
    if (!key || !key_len)
        return false;
    if (key[0] == 'p' || key[0] == 'd')
        return valid_path(key + 1, key_len - 1);
    if (key[0] == 'e')
        return parse_edge(key, key_len, NULL, NULL, NULL, NULL);
    if (key[0] == 't')
        return parse_tag(key, key_len, NULL, NULL, NULL, NULL);
    return false;
}

static const uint8_t *slot_key(const SfIndex *index, const SfIndexSlot *slot)
{
    return index->keys + slot->key_off;
}

static const uint8_t *slot_value(const SfIndex *index, const SfIndexSlot *slot)
{
    return index->values + slot->val_off;
}

// FNV-1a: keys are short paths; one multiply per byte, no table.
static uint32_t key_hash(const uint8_t *key, size_t len)
{
    uint32_t h = UINT32_C(2166136261);
    for (size_t i = 0; i < len; i++)
        h = (h ^ key[i]) * UINT32_C(16777619);
    return h % SF_INDEX_HASH_SLOTS;
}

// Bucket holding key, or the empty bucket where it belongs.
static uint32_t *hash_bucket(SfIndex *index, const uint8_t *key, size_t len)
{
    uint32_t i = key_hash(key, len);
    while (index->hash[i]) {
        const SfIndexSlot *slot = &index->slots[index->hash[i] - 1];
        if (slot->key_len == len && !memcmp(slot_key(index, slot), key, len))
            break;
        i = i + 1 == SF_INDEX_HASH_SLOTS ? 0 : i + 1;
    }
    return &index->hash[i];
}

static SfIndexSlot *find_slot(SfIndex *index, const uint8_t *key,
                              size_t key_len)
{
    uint32_t n = *hash_bucket(index, key, key_len);
    return n ? &index->slots[n - 1] : NULL;
}

void sf_index_init(SfIndex *index)
{
    if (!index)
        return;
    memset(index, 0, sizeof *index);
    index->gc_candidate = UINT64_MAX; // standalone: no peer can resurrect a key
}

static int origin_slot(const SfIndex *index, uint32_t origin)
{
    for (uint32_t i = 0; i < index->origin_count; i++)
        if (index->origins[i] == origin)
            return (int)i;
    return -1;
}

uint64_t sf_index_vv(const SfIndex *index, uint32_t origin)
{
    int i = index ? origin_slot(index, origin) : -1;
    return i < 0 ? 0 : index->vv[i];
}

bool sf_index_retired(const SfIndex *index, uint32_t origin, uint64_t *last)
{
    int i = index ? origin_slot(index, origin) : -1;
    if (i < 0 || !index->retired[i])
        return false;
    if (last)
        *last = index->retired[i] - 1;
    return true;
}

static int ensure_origin(SfIndex *index, uint32_t origin)
{
    int i = origin_slot(index, origin);
    if (i < 0 && index->origin_count < SF_INDEX_ORIGINS_MAX) {
        i = (int)index->origin_count++;
        index->origins[i] = origin;
        index->vv[i] = 0;
        index->retired[i] = 0;
    }
    return i;
}

static uint32_t get_be32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 |
           p[3];
}

static uint64_t get_be64(const uint8_t *p)
{
    return (uint64_t)get_be32(p) << 32 | get_be32(p + 4);
}

// RETIRE payload is valid and the target fits the origin table, beside
// `reserved` slots the record's own (new) issuer still needs.
static bool retire_ok(const SfIndex *index, const uint8_t *value, size_t len,
                      uint32_t reserved)
{
    return len == 12 && value && get_be32(value) &&
           get_be64(value + 4) < UINT64_MAX &&
           (origin_slot(index, get_be32(value)) >= 0 ||
            index->origin_count + reserved < SF_INDEX_ORIGINS_MAX);
}

// (lamport, origin) total order: Lamport 1978, ties broken by origin id.
static bool stamp_newer(uint64_t lamport, uint32_t origin,
                        const SfIndexSlot *slot)
{
    return lamport > slot->lamport ||
           (lamport == slot->lamport && origin > slot->origin);
}

static const SfIndexSlot *sort_base; // qsort has no context argument

static int by_val_off(const void *a, const void *b)
{
    uint32_t x = sort_base[*(const uint32_t *)a].val_off;
    uint32_t y = sort_base[*(const uint32_t *)b].val_off;
    return (x > y) - (x < y);
}

// Slide live values to the front in val_off order; frees space left by updates.
static void compact_values(SfIndex *index)
{
    static uint32_t order[SF_INDEX_MAX_ENTRIES]; // single-threaded callers
    uint32_t count = 0, write = 0;
    for (uint32_t i = 0; i < index->entry_count; i++)
        if (index->slots[i].val_len)
            order[count++] = i;
    sort_base = index->slots;
    qsort(order, count, sizeof order[0], by_val_off);
    for (uint32_t i = 0; i < count; i++) {
        SfIndexSlot *slot = &index->slots[order[i]];
        memmove(index->values + write, index->values + slot->val_off,
                slot->val_len);
        slot->val_off = write;
        write += slot->val_len;
    }
    index->value_used = write;
}

static bool reserve_value(SfIndex *index, size_t len)
{
    if (index->value_used + len <= SF_INDEX_VALUE_BYTES)
        return true;
    compact_values(index);
    return index->value_used + len <= SF_INDEX_VALUE_BYTES;
}

// A tombstone may go once every write it could lose to has been seen
// (gc_horizon, see DESIGN.md "GC tombstone").
static bool droppable(const SfIndexSlot *slot, uint64_t horizon)
{
    return !slot->live && slot->lamport <= horizon;
}

// The watermark is the highest tombstone that may go, dropped or not: it
// then follows from the records and the horizon alone, not from when the
// slot table filled, so a compacted log rebuilds it.
static void raise_watermark(SfIndex *index, uint64_t lamport)
{
    if (lamport <= index->gc_horizon && lamport > index->gc_watermark)
        index->gc_watermark = lamport;
}

// Drop dead slots and their key bytes; key_off grows with slot order.
static void compact_slots(SfIndex *index)
{
    uint32_t used = 0, key_used = 0;
    for (uint32_t i = 0; i < index->entry_count; i++) {
        SfIndexSlot slot = index->slots[i];
        if (droppable(&slot, index->gc_horizon)) {
            if (slot.lamport > index->gc_watermark)
                index->gc_watermark = slot.lamport;
            continue;
        }
        memmove(index->keys + key_used, index->keys + slot.key_off,
                slot.key_len);
        slot.key_off = key_used;
        key_used += slot.key_len;
        index->slots[used++] = slot;
    }
    index->entry_count = used;
    index->key_used = key_used;
    memset(index->hash, 0, sizeof index->hash);
    for (uint32_t i = 0; i < used; i++)
        *hash_bucket(index, slot_key(index, &index->slots[i]),
                     index->slots[i].key_len) = i + 1;
}

static bool slots_full(const SfIndex *index, size_t key_len)
{
    return index->entry_count >= SF_INDEX_MAX_ENTRIES ||
           index->key_used + key_len > SF_INDEX_KEY_BYTES;
}

// Room for `keys` more keys of key_bytes in all after compaction at horizon
// (O(n) only when full).
static bool room_for_keys(const SfIndex *index, uint64_t keys,
                          uint64_t key_bytes, uint64_t horizon)
{
    if (index->entry_count + keys <= SF_INDEX_MAX_ENTRIES &&
        index->key_used + key_bytes <= SF_INDEX_KEY_BYTES)
        return true;
    uint64_t count = 0, bytes = 0;
    for (uint32_t i = 0; i < index->entry_count; i++) {
        if (!droppable(&index->slots[i], horizon)) {
            count++;
            bytes += index->slots[i].key_len;
        }
    }
    return count + keys <= SF_INDEX_MAX_ENTRIES &&
           bytes + key_bytes <= SF_INDEX_KEY_BYTES;
}

static bool room_for_key(const SfIndex *index, size_t key_len, uint64_t horizon)
{
    return room_for_keys(index, 1, key_len, horizon);
}

static bool store_new(SfIndex *index, unsigned op, const uint8_t *key,
                      size_t key_len, const uint8_t *value, size_t value_len,
                      uint64_t seq, const SfStamp *stamp)
{
    bool live = op == SF_WAL_PUT;
    // Deleting an unknown key leaves a tombstone only while it can still win.
    // Skipped, it counts as dropped: replay of a compacted log, which lacks
    // the key's earlier writes, comes here for a tombstone the log dropped.
    if (!live && stamp->lamport <= index->gc_horizon) {
        raise_watermark(index, stamp->lamport);
        index->last_seq = seq;
        return true;
    }
    if (slots_full(index, key_len))
        compact_slots(index);
    if (slots_full(index, key_len))
        return false;
    bool store_value = value_len;
    if (store_value && !reserve_value(index, value_len))
        return false;
    SfIndexSlot *slot = &index->slots[index->entry_count];
    slot->key_off = index->key_used;
    slot->key_len = (uint32_t)key_len;
    memcpy(index->keys + index->key_used, key, key_len);
    index->key_used += (uint32_t)key_len;
    slot->val_off = index->value_used;
    slot->val_len = store_value ? (uint32_t)value_len : 0;
    if (store_value) {
        memcpy(index->values + index->value_used, value, value_len);
        index->value_used += (uint32_t)value_len;
    }
    slot->live = live;
    slot->origin = stamp->origin;
    slot->lamport = stamp->lamport;
    index->entry_count++;
    *hash_bucket(index, key, key_len) = index->entry_count;
    index->value_bytes += slot->val_len;
    index->last_seq = seq;
    return true;
}

// WAL order is authoritative: a record reaches the WAL as PUT/DELETE only if
// it won last-writer-wins when appended, so replay never compares stamps.
static bool apply_data(SfIndex *index, unsigned op, uint64_t seq,
                       const SfStamp *stamp, const uint8_t *key,
                       size_t key_len, const uint8_t *value, size_t value_len)
{
    if ((value_len && !value) || !valid_key(key, key_len))
        return false;
    SfIndexSlot *slot = find_slot(index, key, key_len);
    if (!slot)
        return store_new(index, op, key, key_len, value, value_len, seq,
                         stamp);
    slot->origin = stamp->origin;
    slot->lamport = stamp->lamport;
    index->value_bytes -= slot->val_len;
    if (op == SF_WAL_DELETE) {
        slot->live = false;
        slot->val_len = 0;
        raise_watermark(index, stamp->lamport);
        index->last_seq = seq;
        return true;
    }
    if (!value_len) {
        slot->val_off = index->value_used;
        slot->val_len = 0;
    } else if (slot->live && slot->val_len >= value_len) {
        memcpy(index->values + slot->val_off, value, value_len);
        slot->val_len = (uint32_t)value_len;
    } else {
        slot->val_len = 0;
        if (!reserve_value(index, value_len))
            return false;
        slot->val_off = index->value_used;
        slot->val_len = (uint32_t)value_len;
        memcpy(index->values + index->value_used, value, value_len);
        index->value_used += (uint32_t)value_len;
    }
    index->value_bytes += slot->val_len;
    slot->live = true;
    index->last_seq = seq;
    return true;
}

bool sf_index_apply(void *ctx, unsigned op, uint64_t seq,
                    const SfStamp *stamp, const uint8_t *key, size_t key_len,
                    const uint8_t *value, size_t value_len)
{
    SfIndex *index = ctx;
    if (!index || !stamp || !seq || seq <= index->last_seq)
        return false;
    if (op == SF_WAL_IDENT) {
        if (!stamp->origin || (index->self && index->self != stamp->origin))
            return false;
        index->self = stamp->origin;
        index->last_seq = seq;
        return true;
    }
    if (op == SF_WAL_HORIZON) {
        if (stamp->lamport > index->gc_horizon) {
            index->gc_horizon = stamp->lamport;
            for (uint32_t i = 0; i < index->entry_count; i++)
                if (!index->slots[i].live)
                    raise_watermark(index, index->slots[i].lamport);
        }
        index->last_seq = seq;
        return true;
    }
    if (op != SF_WAL_PUT && op != SF_WAL_DELETE && op != SF_WAL_NOOP &&
        op != SF_WAL_RETIRE)
        return false;
    if (op == SF_WAL_RETIRE &&
        !retire_ok(index, value, value_len,
                   origin_slot(index, stamp->origin) < 0))
        return false;
    // Each origin's writes arrive gap-free (version vector, Parker 1983).
    int i = ensure_origin(index, stamp->origin);
    if (i < 0 || stamp->oseq != index->vv[i] + 1)
        return false;
    if (op == SF_WAL_RETIRE) {
        // Concurrent retirements keep the highest cut: max commutes, and every
        // record below it exists at its issuer, so it still reaches everyone.
        int t = ensure_origin(index, get_be32(value));
        uint64_t cut = get_be64(value + 4) + 1;
        if (t < 0)
            return false;
        if (cut > index->retired[t])
            index->retired[t] = cut;
        op = SF_WAL_NOOP; // no key data; the dot below still advances
    }
    // v1 history was totally ordered by its old 2-node protocol: its
    // tombstones are as droppable as they were before stamps existed.
    if (!stamp->origin && stamp->lamport > index->gc_horizon)
        index->gc_horizon = stamp->lamport;
    if (op != SF_WAL_NOOP &&
        !apply_data(index, op, seq, stamp, key, key_len, value, value_len))
        return false;
    index->vv[i] = stamp->oseq;
    if (stamp->lamport > index->lamport)
        index->lamport = stamp->lamport;
    index->last_seq = seq;
    return true;
}

// A write still shows if its key's slot (tombstones included) holds its
// stamp. Deletes at the GC watermark stay: replay must drop them again to
// rebuild the watermark that stops older writes from coming back.
static bool still_shows(void *ctx, unsigned op, const SfStamp *stamp,
                        const uint8_t *key, size_t key_len)
{
    SfIndex *index = ctx;
    const SfIndexSlot *slot = find_slot(index, key, key_len);
    if (op == SF_WAL_DELETE && stamp->lamport == index->gc_watermark)
        return true;
    return slot && slot->origin == stamp->origin &&
           slot->lamport == stamp->lamport;
}

// Slots GC must keep. When droppable tombstones go depends on when the
// slot table filled, which a compacted log does not repeat.
static uint32_t kept_slots(const SfIndex *index)
{
    uint32_t kept = 0;
    for (uint32_t i = 0; i < index->entry_count; i++)
        kept += !droppable(&index->slots[i], index->gc_horizon);
    return kept;
}

static bool same_index(const SfIndex *a, const SfIndex *b)
{
    if (kept_slots(a) != kept_slots(b) || a->gc_watermark != b->gc_watermark ||
        a->value_bytes != b->value_bytes ||
        a->last_seq != b->last_seq || a->self != b->self ||
        a->lamport != b->lamport || a->origin_count != b->origin_count ||
        a->gc_horizon != b->gc_horizon)
        return false;
    for (uint32_t i = 0; i < a->origin_count; i++)
        if (a->origins[i] != b->origins[i] || a->vv[i] != b->vv[i] ||
            a->retired[i] != b->retired[i])
            return false;
    for (uint32_t i = 0; i < a->entry_count; i++) {
        const SfIndexSlot *x = &a->slots[i];
        if (droppable(x, a->gc_horizon))
            continue;
        const SfIndexSlot *y =
            find_slot((SfIndex *)b, slot_key(a, x), x->key_len);
        if (!y || y->live != x->live || y->origin != x->origin ||
            y->lamport != x->lamport || y->val_len != x->val_len ||
            memcmp(slot_value(a, x), slot_value(b, y), x->val_len))
            return false;
    }
    return true;
}

bool sf_index_compact(SfIndex *index, SfWal *wal, const char *path)
{
    static SfWal copy;
    static SfIndex check;
    char tmp[4096];
    int n = path ? snprintf(tmp, sizeof tmp, "%s.compact", path) : -1;
    if (!index || !wal || n < 0 || (size_t)n >= sizeof tmp ||
        (unlink(tmp) < 0 && errno != ENOENT) ||
        !sf_wal_compact_to(wal, tmp, still_shows, index, &copy))
        return false;
    if (!sf_index_load(&check, &copy) || !same_index(index, &check) ||
        !sf_wal_replace(wal, &copy, tmp, path)) {
        if (copy.fd >= 0) { // not renamed: the old log is still in use
            sf_wal_close(&copy);
            unlink(tmp);
        }
        return false;
    }
    return true;
}

bool sf_index_load(SfIndex *index, SfWal *wal)
{
    if (!index || !wal)
        return false;
    sf_index_init(index);
    if (!sf_wal_scan(wal, sf_index_apply, index)) {
        sf_index_init(index);
        return false;
    }
    return true;
}

// Mirrors sf_index_apply's checks so a record is never logged that replay would reject.
bool sf_index_can_apply(const SfIndex *index, unsigned op, const uint8_t *key,
                        size_t key_len, size_t value_len)
{
    if (!index || (op != SF_WAL_PUT && op != SF_WAL_DELETE) ||
        (op == SF_WAL_DELETE && value_len) || !valid_key(key, key_len))
        return false;
    const SfIndexSlot *slot = find_slot((SfIndex *)index, key, key_len);
    uint64_t horizon = index->gc_candidate > index->gc_horizon
                           ? index->gc_candidate
                           : index->gc_horizon;
    if (!slot && op == SF_WAL_PUT && !room_for_key(index, key_len, horizon))
        return false;
    if (op == SF_WAL_DELETE || !value_len ||
        (slot && slot->live && slot->val_len >= value_len))
        return true;
    uint64_t others = index->value_bytes - (slot ? slot->val_len : 0);
    return others + value_len <= SF_INDEX_VALUE_BYTES;
}

static bool append_apply(SfIndex *index, SfWal *wal, const SfStamp *stamp,
                         unsigned op, const uint8_t *key, size_t key_len,
                         const uint8_t *value, size_t value_len,
                         uint64_t *seq_out)
{
    uint64_t seq = 0;
    if (!sf_wal_append_stamped(wal, stamp, op, key, key_len, value, value_len,
                               &seq))
        return false;
    if (!sf_index_apply(index, op, seq, stamp, key, key_len, value,
                        value_len)) {
        // Unreachable when the preflight checks hold. If not, take the record
        // back out and rebuild, so the WAL never holds what replay rejects.
        if (!sf_wal_truncate(wal, seq) || !sf_index_load(index, wal))
            wal->next_seq = UINT64_MAX; // fail closed: no more appends
        return false;
    }
    if (seq_out)
        *seq_out = seq;
    return true;
}

// Random, so independent writers (daemon, FUSE, chrono) never share a dot.
static uint32_t new_origin(void)
{
    uint32_t id = 0;
#ifdef _WIN32
    if (!os_random(&id, sizeof id))
        id = 0;
#else
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd >= 0) {
        if (read(fd, &id, sizeof id) != (ssize_t)sizeof id)
            id = 0;
        close(fd);
    }
#endif
    if (!id) { // no /dev/urandom: mix clock and pid instead
        // ISO C + getpid only: works on every system, no -lrt.
        int stack = 0;
        uint64_t mix = (uint64_t)time(NULL) * 1000000007u ^
                       (uint64_t)clock() ^ (uint64_t)(uintptr_t)&stack ^
                       (uint64_t)getpid() << 32;
        mix ^= mix >> 33;
        mix *= UINT64_C(0xff51afd7ed558ccd);
        id = (uint32_t)(mix ^ mix >> 33);
    }
    return id ? id : 1;
}

// Logs the pending GC horizon right before a compaction needs it, so replay
// drops exactly the tombstones the live index dropped.
static bool log_horizon(SfIndex *index, SfWal *wal, size_t key_len)
{
    if (!slots_full(index, key_len) ||
        index->gc_candidate <= index->gc_horizon)
        return true;
    // Standalone the candidate is "everything" (UINT64_MAX); log only what
    // exists, or a later replicated run would drop tombstones it still needs.
    uint64_t horizon = index->gc_candidate < index->lamport ? index->gc_candidate
                                                            : index->lamport;
    if (horizon <= index->gc_horizon)
        return true;
    SfStamp stamp = {0, 0, horizon};
    return append_apply(index, wal, &stamp, SF_WAL_HORIZON, NULL, 0, NULL, 0,
                        NULL);
}

bool sf_index_ensure_self(SfIndex *index, SfWal *wal)
{
    if (!index || !wal)
        return false;
    if (index->self)
        return true;
    uint32_t id;
    do // a reused id would clash with that writer's dots
        id = new_origin();
    while (origin_slot(index, id) >= 0);
    SfStamp ident = {id, 0, 0};
    return append_apply(index, wal, &ident, SF_WAL_IDENT, NULL, 0, NULL, 0,
                        NULL) &&
           sf_wal_sync(wal);
}

bool sf_index_commit(SfIndex *index, SfWal *wal, unsigned op,
                     const uint8_t *key, size_t key_len, const uint8_t *value,
                     size_t value_len, uint64_t *seq_out)
{
    if (!index || !wal || index->frozen ||
        sf_index_retired(index, index->self, NULL) ||
        !sf_index_can_apply(index, op, key, key_len, value_len) ||
        // A first write logs IDENT for a new origin: it needs a slot too.
        ((!index->self || origin_slot(index, index->self) < 0) &&
         index->origin_count == SF_INDEX_ORIGINS_MAX))
        return false;
    if (!sf_index_ensure_self(index, wal) || index->lamport == UINT64_MAX || !log_horizon(index, wal, key_len))
        return false;
    SfStamp stamp = {index->self, sf_index_vv(index, index->self) + 1,
                     index->lamport + 1};
    return append_apply(index, wal, &stamp, op, key, key_len, value, value_len,
                        seq_out);
}

bool sf_index_retire(SfIndex *index, SfWal *wal, uint32_t origin,
                     uint64_t *seq_out)
{
    if (!index || !wal || !origin || origin_slot(index, origin) < 0 ||
        ((!index->self || origin_slot(index, index->self) < 0) &&
         index->origin_count == SF_INDEX_ORIGINS_MAX) ||
        !sf_index_ensure_self(index, wal) || origin == index->self ||
        sf_index_retired(index, index->self, NULL) ||
        index->lamport == UINT64_MAX)
        return false;
    uint64_t last = sf_index_vv(index, origin);
    uint8_t value[12];
    for (unsigned b = 0; b < 4; b++)
        value[b] = (uint8_t)(origin >> (24 - 8 * b));
    for (unsigned b = 0; b < 8; b++)
        value[4 + b] = (uint8_t)(last >> (56 - 8 * b));
    SfStamp stamp = {index->self, sf_index_vv(index, index->self) + 1,
                     index->lamport + 1};
    return append_apply(index, wal, &stamp, SF_WAL_RETIRE, NULL, 0, value,
                        sizeof value, seq_out) &&
           sf_wal_sync(wal);
}

enum SfIndexRemote sf_index_commit_remote(SfIndex *index, SfWal *wal,
                                          const uint8_t *record, size_t len)
{
    unsigned op = 0;
    const uint8_t *key = NULL, *value = NULL;
    size_t key_len = 0, value_len = 0;
    if (!index || !wal ||
        !sf_wal_parse_record(record, len, &op, NULL, &key, &key_len, &value,
                             &value_len))
        return SF_INDEX_REMOTE_REJECTED;
    if (op == SF_WAL_IDENT || op == SF_WAL_HORIZON)
        return SF_INDEX_REMOTE_DUPLICATE; // per-node bookkeeping, not data
    SfStamp stamp;
    sf_wal_record_stamp(record, &stamp);
    int i = origin_slot(index, stamp.origin);
    uint64_t have = i < 0 ? 0 : index->vv[i];
    if (stamp.oseq <= have)
        return SF_INDEX_REMOTE_DUPLICATE;
    // Gap in the origin's stream; our own lost writes (restore from backup
    // would reuse dots); or an unknown writer stamped below a tombstone we
    // already dropped (it could resurrect the key: Demers 1987 "death
    // certificates"). All fail closed.
    // A retired writer no longer holds back GC, so past its cut its records
    // may be stamped below a tombstone we already dropped: refuse those, as
    // for an unknown writer. Later stamps win against any dropped tombstone
    // anyway, so applying them is safe everywhere.
    uint64_t last = 0;
    if (stamp.oseq != have + 1 || (index->self && stamp.origin == index->self) ||
        (i < 0 && stamp.lamport <= index->gc_watermark) ||
        (sf_index_retired(index, stamp.origin, &last) && stamp.oseq > last &&
         stamp.lamport <= index->gc_watermark) ||
        (op == SF_WAL_RETIRE && !retire_ok(index, value, value_len, i < 0)) ||
        (i < 0 && index->origin_count == SF_INDEX_ORIGINS_MAX) ||
        stamp.lamport == UINT64_MAX)
        return SF_INDEX_REMOTE_REJECTED;
    if (op == SF_WAL_PUT || op == SF_WAL_DELETE) {
        const SfIndexSlot *slot = find_slot(index, key, key_len);
        if (slot && !stamp_newer(stamp.lamport, stamp.origin, slot)) {
            op = SF_WAL_NOOP; // lost last-writer-wins; keep only the dot
            key_len = value_len = 0;
        } else if (!slot && op == SF_WAL_DELETE) {
            uint64_t horizon = index->gc_candidate > index->gc_horizon
                                   ? index->gc_candidate
                                   : index->gc_horizon;
            if (stamp.lamport > horizon &&
                !room_for_key(index, key_len, horizon))
                return SF_INDEX_REMOTE_REJECTED;
        } else if (!sf_index_can_apply(index, op, key, key_len, value_len)) {
            return SF_INDEX_REMOTE_REJECTED;
        }
    }
    if (!log_horizon(index, wal, key_len) ||
        !append_apply(index, wal, &stamp, op, key_len ? key : NULL, key_len,
                      value_len ? value : NULL, value_len, NULL))
        return SF_INDEX_REMOTE_REJECTED;
    return SF_INDEX_REMOTE_APPLIED;
}

// shortcut: single-threaded callers only (semfsd loop, FUSE with -s).
static uint8_t joined[SF_WAL_VALUE_MAX];

static bool commit_synced(SfIndex *index, SfWal *wal, unsigned op,
                          const uint8_t *key, size_t key_len,
                          const uint8_t *value, size_t len, uint64_t *seq_out)
{
    return sf_index_commit(index, wal, op, key, key_len, value, len,
                           seq_out) &&
           sf_wal_sync(wal);
}

static bool put_path(SfIndex *index, SfWal *wal, const char *path,
                     const uint8_t *value, size_t len, uint64_t *seq_out)
{
    size_t path_len = strlen(path);
    if (!path_len || path_len + 1 > SF_WAL_KEY_MAX)
        return false;
    uint8_t key[SF_WAL_KEY_MAX];
    key[0] = 'p';
    memcpy(key + 1, path, path_len);
    return commit_synced(index, wal, SF_WAL_PUT, key, path_len + 1, value,
                         len, seq_out);
}

bool sf_index_write(SfIndex *index, SfWal *wal, const char *path,
                    uint64_t offset, const void *data, size_t len,
                    uint64_t *seq_out)
{
    if (!index || !path || (len && !data) || offset > SF_WAL_VALUE_MAX ||
        len > SF_WAL_VALUE_MAX - offset)
        return false;
    // pwrite semantics: overwrite in place, extend past the end, zero-fill holes.
    const uint8_t *old = NULL;
    size_t old_len = 0;
    if (!sf_index_lookup(index, path, &old, &old_len))
        old_len = 0;
    size_t end = (size_t)offset + len;
    const uint8_t *value = data;
    if (offset || len < old_len) {
        if (old_len)
            memcpy(joined, old, old_len);
        if (offset > old_len)
            memset(joined + old_len, 0, (size_t)offset - old_len);
        if (len)
            memcpy(joined + offset, data, len);
        value = joined;
    }
    return put_path(index, wal, path, value, end > old_len ? end : old_len,
                    seq_out);
}

bool sf_index_truncate(SfIndex *index, SfWal *wal, const char *path,
                       uint64_t size, uint64_t *seq_out)
{
    const uint8_t *old = NULL;
    size_t old_len = 0;
    if (!index || !path || size > SF_WAL_VALUE_MAX ||
        !sf_index_lookup(index, path, &old, &old_len))
        return false;
    size_t keep = old_len < size ? old_len : (size_t)size;
    if (keep)
        memcpy(joined, old, keep);
    memset(joined + keep, 0, (size_t)size - keep);
    return put_path(index, wal, path, joined, (size_t)size, seq_out);
}

static bool path_key(uint8_t kind, const char *path, uint8_t *key,
                     size_t *key_len)
{
    size_t len = path ? strlen(path) : 0;
    if (len < 2 || len + 1 > SF_WAL_KEY_MAX ||
        !valid_path((const uint8_t *)path, len))
        return false;
    key[0] = kind;
    memcpy(key + 1, path, len);
    *key_len = len + 1;
    return true;
}

static bool live_key(SfIndex *index, const uint8_t *key, size_t key_len)
{
    const SfIndexSlot *slot = find_slot(index, key, key_len);
    return slot && slot->live;
}

static bool has_children(const SfIndex *index, const char *path, size_t len)
{
    for (uint32_t i = 0; i < index->entry_count; i++) {
        const SfIndexSlot *slot = &index->slots[i];
        const uint8_t *key = slot_key(index, slot);
        if (slot->live && (key[0] == 'p' || key[0] == 'd') &&
            slot->key_len - 1 > len && !memcmp(key + 1, path, len) &&
            key[1 + len] == '/')
            return true;
    }
    return false;
}

// Tag/edge key naming path (as tagged path, edge source or edge target)
// rebuilt for `to`; *len 0 when the key does not mention path.
static bool relinked_key(const uint8_t *key, size_t key_len, const char *path,
                         size_t path_len, const char *to, uint8_t *out,
                         size_t *len)
{
    const uint8_t *a = NULL, *b = NULL;
    size_t a_len = 0, b_len = 0;
    *len = 0;
    bool tag = parse_tag(key, key_len, &a, &a_len, &b, &b_len);
    if (!tag && !parse_edge(key, key_len, &a, &a_len, &b, &b_len))
        return true;
    bool hit_a = a_len == path_len && !memcmp(a, path, path_len);
    bool hit_b = !tag && b_len == path_len && !memcmp(b, path, path_len);
    if (!hit_a && !hit_b)
        return true;
    size_t to_len = strlen(to);
    size_t first = hit_a ? to_len : a_len, second = hit_b ? to_len : b_len;
    if (2 + first + second > SF_WAL_KEY_MAX)
        return false;
    out[0] = key[0];
    memcpy(out + 1, hit_a ? (const uint8_t *)to : a, first);
    out[1 + first] = 0;
    memcpy(out + 2 + first, hit_b ? (const uint8_t *)to : b, second);
    *len = 2 + first + second;
    return true;
}

// Rename moves every tag and edge naming path. Checks key lengths and
// capacity before writing anything: running out halfway left the file moved
// and some tags on the old name. Old keys stay as tombstones (they may still
// win against a peer), so none count as freed. src/dst: keys of the names
// (the file's own value is checked by the first commit, before any write).
static bool relink_fits(SfIndex *index, const char *path, const char *to,
                        uint8_t *src, uint8_t *dst, size_t src_len,
                        size_t dst_len)
{
    uint8_t moved[SF_WAL_KEY_MAX];
    size_t path_len = strlen(path), moved_len = 0;
    uint64_t keys = 0, key_bytes = 0, values = 0;
    for (int pass = 0; pass < 2; pass++) {
        src[0] = dst[0] = pass ? 'd' : 'p';
        const SfIndexSlot *from = find_slot(index, src, src_len);
        if (from && from->live && !find_slot(index, dst, dst_len)) {
            keys++;
            key_bytes += dst_len;
        }
    }
    for (uint32_t i = 0; i < index->entry_count; i++) {
        const SfIndexSlot *slot = &index->slots[i];
        if (!slot->live)
            continue;
        if (!relinked_key(slot_key(index, slot), slot->key_len, path,
                          path_len, to, moved, &moved_len))
            return false;
        if (moved_len && !find_slot(index, moved, moved_len)) {
            keys++;
            key_bytes += moved_len;
        }
        if (moved_len)
            values += slot->val_len;
    }
    uint64_t horizon = index->gc_candidate > index->gc_horizon
                           ? index->gc_candidate
                           : index->gc_horizon;
    return room_for_keys(index, keys, key_bytes, horizon) &&
           index->value_bytes + values <= SF_INDEX_VALUE_BYTES;
}

static bool relink(SfIndex *index, SfWal *wal, const char *path,
                   const char *to, uint64_t *seq_out)
{
    static uint8_t key[SF_WAL_KEY_MAX], moved[SF_WAL_KEY_MAX];
    size_t path_len = strlen(path), moved_len = 0;
    for (bool more = true; more;) {
        more = false;
        for (uint32_t i = 0; i < index->entry_count && !more; i++) {
            const SfIndexSlot *slot = &index->slots[i];
            if (!slot->live ||
                !relinked_key(slot_key(index, slot), slot->key_len, path,
                              path_len, to ? to : path, moved, &moved_len) ||
                !moved_len)
                continue;
            // Copy first: committing may compact the arenas under the slot.
            size_t key_len = slot->key_len, len = slot->val_len;
            memcpy(key, slot_key(index, slot), key_len);
            if (len)
                memcpy(joined, slot_value(index, slot), len);
            if ((to && !sf_index_commit(index, wal, SF_WAL_PUT, moved,
                                        moved_len, joined, len, seq_out)) ||
                !sf_index_commit(index, wal, SF_WAL_DELETE, key, key_len, NULL,
                                 0, seq_out))
                return false;
            more = true;
        }
    }
    return true;
}

bool sf_index_create(SfIndex *index, SfWal *wal, const char *path, bool dir,
                     uint64_t *seq_out)
{
    uint8_t key[SF_WAL_KEY_MAX];
    size_t key_len = 0;
    bool is_dir = false;
    if (!index || !path_key(dir ? 'd' : 'p', path, key, &key_len) ||
        sf_index_exists(index, path, &is_dir))
        return false;
    return commit_synced(index, wal, SF_WAL_PUT, key, key_len, NULL, 0,
                         seq_out);
}

bool sf_index_remove(SfIndex *index, SfWal *wal, const char *path,
                     uint64_t *seq_out)
{
    uint8_t file[SF_WAL_KEY_MAX], dir[SF_WAL_KEY_MAX];
    size_t key_len = 0;
    if (!index || !path_key('p', path, file, &key_len) ||
        has_children(index, path, key_len - 1))
        return false;
    memcpy(dir, file, key_len);
    dir[0] = 'd';
    bool has_file = live_key(index, file, key_len);
    bool has_dir = live_key(index, dir, key_len);
    return (has_file || has_dir) &&
           (!has_file || sf_index_commit(index, wal, SF_WAL_DELETE, file,
                                         key_len, NULL, 0, seq_out)) &&
           (!has_dir || sf_index_commit(index, wal, SF_WAL_DELETE, dir,
                                        key_len, NULL, 0, seq_out)) &&
           relink(index, wal, path, NULL, seq_out) && sf_wal_sync(wal);
}

// 1: go ahead, 0: same name (nothing to do), -1: refused.
static int rename_check(SfIndex *index, const char *from, const char *to,
                        uint8_t *src, size_t *src_len, uint8_t *dst,
                        size_t *dst_len, bool *busy_dir)
{
    if (busy_dir)
        *busy_dir = false;
    if (!index || !path_key('p', from, src, src_len) ||
        !path_key('p', to, dst, dst_len))
        return -1;
    bool from_dir = false, to_dir = false;
    if (!sf_index_exists(index, from, &from_dir))
        return -1;
    if (*src_len == *dst_len && !memcmp(src, dst, *src_len))
        return 0;
    if (has_children(index, from, *src_len - 1)) {
        if (busy_dir)
            *busy_dir = true;
        return -1;
    }
    if (*dst_len > *src_len && !memcmp(dst, src, *src_len) &&
        dst[*src_len] == '/')
        return -1;
    if ((sf_index_exists(index, to, &to_dir) &&
         (to_dir != from_dir || has_children(index, to, *dst_len - 1))) ||
        !relink_fits(index, from, to, src, dst, *src_len, *dst_len))
        return -1;
    return 1;
}

bool sf_index_rename_ok(SfIndex *index, const char *from, const char *to,
                        bool *busy_dir)
{
    uint8_t src[SF_WAL_KEY_MAX], dst[SF_WAL_KEY_MAX];
    size_t src_len = 0, dst_len = 0;
    return rename_check(index, from, to, src, &src_len, dst, &dst_len,
                        busy_dir) >= 0;
}

// Two records (put new, delete old): a crash in between leaves both names, never neither.
bool sf_index_rename(SfIndex *index, SfWal *wal, const char *from,
                     const char *to, bool *busy_dir, uint64_t *seq_out)
{
    uint8_t src[SF_WAL_KEY_MAX], dst[SF_WAL_KEY_MAX];
    size_t src_len = 0, dst_len = 0;
    int check = rename_check(index, from, to, src, &src_len, dst, &dst_len,
                             busy_dir);
    if (check <= 0)
        return check == 0;
    for (int pass = 0; pass < 2; pass++) {
        src[0] = dst[0] = pass ? 'd' : 'p';
        const SfIndexSlot *slot = find_slot(index, src, src_len);
        if (!slot || !slot->live)
            continue;
        // Copy first: committing may compact the value arena under the slot.
        size_t len = slot->val_len;
        if (len)
            memcpy(joined, slot_value(index, slot), len);
        if (!sf_index_commit(index, wal, SF_WAL_PUT, dst, dst_len, joined, len,
                             seq_out) ||
            !sf_index_commit(index, wal, SF_WAL_DELETE, src, src_len, NULL, 0,
                             seq_out))
            return false;
    }
    return relink(index, wal, from, to, seq_out) && sf_wal_sync(wal);
}

bool sf_index_lookup(const SfIndex *index, const char *path,
                     const uint8_t **value, size_t *value_len)
{
    if (!index || !path || !value || !value_len)
        return false;
    size_t len = strlen(path);
    if (!valid_path((const uint8_t *)path, len) ||
        len + 1 > SF_WAL_KEY_MAX)
        return false;
    uint8_t key[SF_WAL_KEY_MAX];
    key[0] = 'p';
    memcpy(key + 1, path, len);
    const SfIndexSlot *slot = find_slot((SfIndex *)index, key, len + 1);
    if (!slot || !slot->live)
        return false;
    *value = slot_value(index, slot);
    *value_len = slot->val_len;
    return true;
}

bool sf_index_exists(const SfIndex *index, const char *path, bool *is_dir)
{
    if (!index || !path || !is_dir)
        return false;
    size_t len = strlen(path);
    if (!valid_path((const uint8_t *)path, len) ||
        len + 1 > SF_WAL_KEY_MAX)
        return false;
    if (len == 1) {
        *is_dir = true;
        return true;
    }
    bool found = false, directory = false;
    for (uint32_t i = 0; i < index->entry_count; i++) {
        const SfIndexSlot *slot = &index->slots[i];
        if (!slot->live || slot->key_len < 2)
            continue;
        const uint8_t *key = slot_key(index, slot);
        if (key[0] != 'p' && key[0] != 'd')
            continue;
        const uint8_t *entry = key + 1;
        size_t entry_len = slot->key_len - 1;
        if (entry_len == len && !memcmp(entry, path, len))
            *(key[0] == 'd' ? &directory : &found) = true;
        else if (entry_len > len && !memcmp(entry, path, len) &&
                 entry[len] == '/')
            directory = true;
    }
    if (!found && !directory)
        return false;
    *is_dir = directory;
    return true;
}

uint64_t sf_index_stamp(const SfIndex *index, const char *path)
{
    size_t len = path ? strlen(path) : 0;
    if (!index || !valid_path((const uint8_t *)path, len))
        return 0;
    uint64_t stamp = 0;
    for (uint32_t i = 0; i < index->entry_count; i++) {
        const SfIndexSlot *slot = &index->slots[i];
        const uint8_t *key = slot_key(index, slot);
        size_t key_path = slot->key_len ? slot->key_len - 1 : 0;
        if (!key_path || (key[0] != 'p' && key[0] != 'd') ||
            slot->lamport <= stamp)
            continue;
        if (len == 1 || (key_path >= len && !memcmp(key + 1, path, len) &&
                         (key_path == len || key[1 + len] == '/')))
            stamp = slot->lamport;
    }
    return stamp;
}

static bool same_name(const SfIndexEntry *entry, const uint8_t *name,
                      size_t len)
{
    return entry->name_len == len && !memcmp(entry->name, name, len);
}

static int name_order(const SfIndexEntry *left, const SfIndexEntry *right)
{
    size_t common = left->name_len < right->name_len ? left->name_len
                                                     : right->name_len;
    int order = memcmp(left->name, right->name, common);
    if (order)
        return order;
    return (left->name_len > right->name_len) -
           (left->name_len < right->name_len);
}

static void sort_entries(SfIndexEntry *entries, size_t count)
{
    for (size_t i = 1; i < count; i++) {
        SfIndexEntry item = entries[i];
        size_t j = i;
        while (j && name_order(&entries[j - 1], &item) > 0) {
            entries[j] = entries[j - 1];
            j--;
        }
        entries[j] = item;
    }
}

bool sf_index_list(const SfIndex *index, const char *dir,
                   SfIndexEntry *entries, size_t capacity, size_t *count)
{
    if (!index || !dir || !entries || !count)
        return false;
    size_t dir_len = strlen(dir);
    if (!valid_path((const uint8_t *)dir, dir_len) ||
        dir_len + 1 > SF_WAL_KEY_MAX) {
        *count = 0;
        return false;
    }
    size_t used = 0;
    for (uint32_t i = 0; i < index->entry_count; i++) {
        const SfIndexSlot *slot = &index->slots[i];
        if (!slot->live || slot->key_len < 2)
            continue;
        const uint8_t *key = slot_key(index, slot);
        if (key[0] != 'p' && key[0] != 'd')
            continue;
        const uint8_t *path = key + 1;
        size_t path_len = slot->key_len - 1;
        size_t start;
        if (dir_len == 1) {
            start = 1;
        } else {
            if (path_len <= dir_len || memcmp(path, dir, dir_len) ||
                path[dir_len] != '/')
                continue;
            start = dir_len + 1;
        }
        if (start >= path_len)
            continue;
        const uint8_t *rest = path + start;
        size_t rest_len = path_len - start;
        const uint8_t *slash = memchr(rest, '/', rest_len);
        unsigned type = slash || key[0] == 'd' ? SF_INDEX_DIR : SF_INDEX_FILE;
        size_t name_len = slash ? (size_t)(slash - rest) : rest_len;
        bool found = false;
        for (size_t j = 0; j < used; j++) {
            if (same_name(&entries[j], rest, name_len)) {
                if (type == SF_INDEX_DIR)
                    entries[j].type = SF_INDEX_DIR;
                found = true;
                break;
            }
        }
        if (found)
            continue;
        if (used >= capacity) {
            *count = used;
            return false;
        }
        entries[used].name = rest;
        entries[used].name_len = name_len;
        entries[used].type = type;
        used++;
    }
    sort_entries(entries, used);
    *count = used;
    return true;
}

bool sf_index_tags(const SfIndex *index, const char *path,
                   SfIndexRef *tags, size_t capacity, size_t *count)
{
    if (!index || !path || !tags || !count)
        return false;
    size_t path_len = strlen(path);
    if (!valid_path((const uint8_t *)path, path_len) ||
        path_len + 1 > SF_WAL_KEY_MAX) {
        *count = 0;
        return false;
    }
    size_t used = 0;
    for (uint32_t i = 0; i < index->entry_count; i++) {
        const SfIndexSlot *slot = &index->slots[i];
        if (!slot->live)
            continue;
        const uint8_t *key = slot_key(index, slot);
        const uint8_t *tag_path, *tag;
        size_t tag_path_len, tag_len;
        if (!parse_tag(key, slot->key_len, &tag_path, &tag_path_len,
                       &tag, &tag_len))
            continue;
        if (tag_path_len != path_len || memcmp(tag_path, path, path_len))
            continue;
        if (used >= capacity) {
            *count = used;
            return false;
        }
        tags[used].bytes = tag;
        tags[used].len = tag_len;
        used++;
    }
    *count = used;
    return true;
}

static bool edge_query(const SfIndex *index, const char *path,
                       SfIndexRef *out, size_t capacity, size_t *count,
                       bool want_from)
{
    if (!index || !path || !out || !count)
        return false;
    size_t path_len = strlen(path);
    if (!valid_path((const uint8_t *)path, path_len) ||
        path_len + 1 > SF_WAL_KEY_MAX) {
        *count = 0;
        return false;
    }
    size_t used = 0;
    for (uint32_t i = 0; i < index->entry_count; i++) {
        const SfIndexSlot *slot = &index->slots[i];
        if (!slot->live)
            continue;
        const uint8_t *key = slot_key(index, slot);
        const uint8_t *from, *to;
        size_t from_len, to_len;
        if (!parse_edge(key, slot->key_len, &from, &from_len, &to, &to_len))
            continue;
        const uint8_t *match = want_from ? from : to;
        size_t match_len = want_from ? from_len : to_len;
        if (match_len != path_len || memcmp(match, path, path_len))
            continue;
        if (used >= capacity) {
            *count = used;
            return false;
        }
        out[used].bytes = want_from ? to : from;
        out[used].len = want_from ? to_len : from_len;
        used++;
    }
    *count = used;
    return true;
}

bool sf_index_edges(const SfIndex *index, const char *from,
                    SfIndexRef *targets, size_t capacity, size_t *count)
{
    return edge_query(index, from, targets, capacity, count, true);
}

bool sf_index_backlinks(const SfIndex *index, const char *to,
                        SfIndexRef *sources, size_t capacity, size_t *count)
{
    return edge_query(index, to, sources, capacity, count, false);
}
