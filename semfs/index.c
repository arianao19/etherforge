#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif // glibc < 2.12 shows pread with XSI
#include "index.h"

#include <errno.h>
#include <fcntl.h>
#include <time.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "monotime.h"

typedef struct {
    uint32_t origin;
    uint64_t oseq;
} SfId;

typedef struct {
    uint8_t level;
    uint32_t index;
    bool appended;
    SfId ids[SF_PAGE_IDS];
} SfDirtyPage;

struct SfSession {
    bool used, dirty, large;
    bool pending_sync;
    char path[SF_WAL_KEY_MAX];
    uint8_t *buf; // inline content (small) or one 64 KiB chunk (large)
    uint64_t size;
    uint64_t lru, last_used_ms;
    SfStamp base;
    bool has_base;
    uint8_t depth;
    SfId *top; // 1024 ids when large
    SfDirtyPage **pages;
    uint32_t page_count, page_cap;
    uint32_t *page_hash; // SfDirtyPage index + 1; 0 empty
    uint32_t hash_cap;
    uint64_t buf_chunk;
    uint32_t buf_len;
    bool buf_dirty;
    uint64_t pending_seq;
};
typedef struct SfSession SfSession;
typedef struct SfVersion SfVersion;
#define SF_SESSION_BUF (SF_WAL_VALUE_MAX > SF_CHUNK_SIZE ? SF_WAL_VALUE_MAX \
                                                       : SF_CHUNK_SIZE)

#define SF_DOT_V3 (UINT64_C(1) << 63)
#define SF_DOT_CHUNK (UINT64_C(1) << 62)
#define SF_DOT_OFFSET_MASK (~(SF_DOT_V3 | SF_DOT_CHUNK))

static int origin_slot(const SfIndex *index, uint32_t origin);
static uint32_t get_be32(const uint8_t *p);
static uint64_t get_be64(const uint8_t *p);
static void put_be32(uint8_t *p, uint32_t value);
static void put_be64(uint8_t *p, uint64_t value);
static bool dot_lookup(const SfIndex *index, const SfStamp *stamp,
                       unsigned *version, uint64_t *offset);
static bool decode_version(const uint8_t *value, size_t len, SfVersion *out);
static bool append_apply_version(SfIndex *index, SfWal *wal,
                                 unsigned version, const SfStamp *stamp,
                                 unsigned op, const uint8_t *key,
                                 size_t key_len, const uint8_t *value,
                                 size_t value_len, uint64_t *seq_out);
static bool discard_new_session(SfIndex *index, const char *path,
                                bool existed);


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

static bool ensure_read_buf(SfIndex *index)
{
    if (!index->read_buf)
        index->read_buf = malloc(SF_WAL_RECORD_MAX);
    return index->read_buf != NULL;
}

static bool pread_all(int fd, void *buf, size_t len, uint64_t offset)
{
    uint8_t *p = buf;
    while (len) {
        ssize_t n = pread(fd, p, len, (off_t)offset);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0 || (size_t)n > len)
            return false;
        p += (size_t)n;
        len -= (size_t)n;
        offset += (uint64_t)n;
    }
    return true;
}

static int head_cmp(const SfHead *a, const SfHead *b)
{
    if (a->stamp.lamport != b->stamp.lamport)
        return a->stamp.lamport > b->stamp.lamport ? -1 : 1;
    if (a->stamp.origin != b->stamp.origin)
        return a->stamp.origin > b->stamp.origin ? -1 : 1;
    if (a->stamp.oseq != b->stamp.oseq)
        return a->stamp.oseq > b->stamp.oseq ? -1 : 1;
    return 0;
}

static void slot_refresh(SfIndexSlot *slot)
{
    for (uint32_t i = 1; i < slot->head_count; i++) {
        SfHead item = slot->heads[i];
        uint32_t j = i;
        while (j && head_cmp(&slot->heads[j - 1], &item) > 0) {
            slot->heads[j] = slot->heads[j - 1];
            j--;
        }
        slot->heads[j] = item;
    }
    if (!slot->head_count) {
        slot->rec_off = slot->rec_len = slot->val_len = 0;
        slot->size = slot->mtime = slot->oseq = 0;
        slot->origin = 0;
        slot->lamport = 0;
        slot->kind = 0;
        slot->live = false;
        return;
    }
    uint32_t best = 0;
    for (uint32_t i = 0; i < slot->head_count; i++)
        if (slot->heads[i].live) {
            best = i;
            break;
        }
    const SfHead *h = &slot->heads[best];
    slot->rec_off = h->rec_off;
    slot->rec_len = h->rec_len;
    slot->val_len = h->val_len;
    slot->size = h->size;
    slot->mtime = h->mtime;
    slot->oseq = h->stamp.oseq;
    slot->origin = h->stamp.origin;
    slot->lamport = h->stamp.lamport;
    slot->kind = h->kind;
    slot->live = h->live;
}

static uint32_t slot_main_index(const SfIndexSlot *slot)
{
    for (uint32_t i = 0; i < slot->head_count; i++)
        if (slot->heads[i].live)
            return i;
    return 0;
}

static void slot_remove_head(SfIndexSlot *slot, uint32_t at)
{
    if (at >= slot->head_count)
        return;
    if (at + 1 < slot->head_count)
        memmove(&slot->heads[at], &slot->heads[at + 1],
                (size_t)(slot->head_count - at - 1) * sizeof *slot->heads);
    slot->head_count--;
    slot_refresh(slot);
}

static void slot_add_head(SfIndexSlot *slot, const SfHead *head)
{
    slot->heads[slot->head_count++] = *head;
    slot_refresh(slot);
}

static int slot_find_head(const SfIndexSlot *slot, const SfStamp *stamp)
{
    for (uint32_t i = 0; i < slot->head_count; i++)
        if (slot->heads[i].stamp.origin == stamp->origin &&
            slot->heads[i].stamp.oseq == stamp->oseq &&
            slot->heads[i].stamp.lamport == stamp->lamport)
            return (int)i;
    return -1;
}

static int slot_find_v2_head(const SfIndexSlot *slot)
{
    for (uint32_t i = 0; i < slot->head_count; i++)
        if (slot->heads[i].kind == 2)
            return (int)i;
    return -1;
}

static bool stamp_le_lamport_origin(const SfStamp *a, const SfStamp *b)
{
    return a->lamport < b->lamport ||
           (a->lamport == b->lamport && a->origin <= b->origin);
}

static bool stamp_le_full(const SfStamp *a, const SfStamp *b)
{
    if (a->lamport != b->lamport)
        return a->lamport < b->lamport;
    if (a->origin != b->origin)
        return a->origin < b->origin;
    return a->oseq <= b->oseq;
}

static void slot_set_v2_kill(SfIndexSlot *slot, const SfStamp *base)
{
    if (!slot->has_v2_kill || !stamp_le_lamport_origin(base, &slot->v2_kill)) {
        slot->v2_kill = *base;
        slot->has_v2_kill = true;
    }
}

static void slot_bump_generation(SfIndexSlot *slot, const SfStamp *stamp)
{
    if (!slot->has_generation || !stamp_le_full(stamp, &slot->generation)) {
        slot->generation = *stamp;
        slot->has_generation = true;
    }
}

static uint64_t stamp_token(const SfStamp *stamp)
{
    uint8_t bytes[20];
    put_be32(bytes, stamp->origin);
    put_be64(bytes + 4, stamp->oseq);
    put_be64(bytes + 12, stamp->lamport);
    uint64_t hash = UINT64_C(1469598103934665603);
    for (size_t i = 0; i < sizeof bytes; i++) {
        hash ^= bytes[i];
        hash *= UINT64_C(1099511628211);
    }
    return hash;
}

typedef struct {
    uint8_t kind;
    const uint8_t *path;
    size_t path_len;
    SfStamp base;
} SfVersionKill;

struct SfVersion {
    uint64_t size, mtime;
    bool has_base;
    SfStamp base;
    bool has_legacy_kill;
    SfStamp legacy_kill;
    bool has_generation;
    SfStamp generation;
    bool is_new;
    uint8_t kill_count;
    SfVersionKill kills[SF_RENAME_KILLS_MAX];
    uint8_t depth;
    const uint8_t *payload;
    size_t payload_len;
};

typedef struct {
    SfHead *heads;
    SfHead *kill_heads[SF_RENAME_KILLS_MAX];
    int new_origin;
} ApplyReserve;

static bool dot_lookup_kind(const SfIndex *index, const SfStamp *stamp,
                            unsigned *version, uint64_t *offset, bool *chunk)
{
    int i = origin_slot(index, stamp->origin);
    if (i < 0 || !stamp->oseq || stamp->oseq > index->vv[i] ||
        stamp->oseq > index->dot_cap[i])
        return false;
    uint64_t entry = index->dots[i][stamp->oseq - 1];
    if (version)
        *version = (entry & SF_DOT_V3) ? 3 : 2;
    if (offset)
        *offset = entry & SF_DOT_OFFSET_MASK;
    if (chunk)
        *chunk = (entry & SF_DOT_CHUNK) != 0;
    return true;
}

static bool dot_lookup(const SfIndex *index, const SfStamp *stamp,
                       unsigned *version, uint64_t *offset)
{
    return dot_lookup_kind(index, stamp, version, offset, NULL);
}

static bool decode_version(const uint8_t *value, size_t len, SfVersion *out)
{
    if (!value || len < SF_VERSION_HEAD)
        return false;
    uint64_t size = get_be64(value);
    uint64_t mtime = get_be64(value + 8);
    unsigned flags = value[16];
    uint8_t depth = value[17];
    if ((flags & ~(SF_VERSION_FLAG_BASE | SF_VERSION_FLAG_LEGACY |
                   SF_VERSION_FLAG_RENAME | SF_VERSION_FLAG_NEW |
                   SF_VERSION_FLAG_GENERATION)) ||
        depth > SF_DEPTH_MAX)
        return false;
    bool has_base = (flags & SF_VERSION_FLAG_BASE) != 0;
    bool has_legacy = (flags & SF_VERSION_FLAG_LEGACY) != 0;
    bool has_generation = (flags & SF_VERSION_FLAG_GENERATION) != 0;
    bool has_rename = (flags & SF_VERSION_FLAG_RENAME) != 0;
    size_t hdr = SF_VERSION_HEAD;
    if (has_base)
        hdr += SF_VERSION_BASE;
    if (has_legacy)
        hdr += SF_VERSION_LEGACY;
    if (has_generation)
        hdr += SF_VERSION_GENERATION;
    if (len < hdr)
        return false;
    SfStamp base = {0, 0, 0}, legacy = {0, 0, 0}, generation = {0, 0, 0};
    size_t at = SF_VERSION_HEAD;
    if (has_base) {
        base.origin = get_be32(value + at);
        base.oseq = get_be64(value + at + 4);
        base.lamport = get_be64(value + at + 12);
        at += SF_VERSION_BASE;
    }
    if (has_legacy) {
        legacy.origin = get_be32(value + at);
        legacy.oseq = get_be64(value + at + 4);
        legacy.lamport = get_be64(value + at + 12);
        at += SF_VERSION_LEGACY;
    }
    if (has_generation) {
        generation.origin = get_be32(value + at);
        generation.oseq = get_be64(value + at + 4);
        generation.lamport = get_be64(value + at + 12);
        at += SF_VERSION_GENERATION;
    }
    SfVersionKill kills[SF_RENAME_KILLS_MAX];
    uint8_t kill_count = 0;
    if (has_rename) {
        if (len < at + 1)
            return false;
        kill_count = value[at++];
        if (!kill_count || kill_count > SF_RENAME_KILLS_MAX)
            return false;
        for (uint8_t i = 0; i < kill_count; i++) {
            if (len - at < SF_RENAME_KILL_FIXED)
                return false;
            uint8_t kind = value[at];
            size_t plen = (size_t)value[at + 1] << 8 | value[at + 2];
            if ((kind != 'p' && kind != 'd') || !plen ||
                plen + 1 > SF_WAL_KEY_MAX ||
                len - at < SF_RENAME_KILL_FIXED + plen)
                return false;
            const uint8_t *path = value + at + 3;
            if (!valid_path(path, plen))
                return false;
            kills[i].kind = kind;
            kills[i].path = path;
            kills[i].path_len = plen;
            size_t bp = at + 3 + plen;
            kills[i].base.origin = get_be32(value + bp);
            kills[i].base.oseq = get_be64(value + bp + 4);
            kills[i].base.lamport = get_be64(value + bp + 12);
            at += SF_RENAME_KILL_FIXED + plen;
        }
        hdr = at;
    }
    if (depth == 0) {
        if (size > SF_INLINE_MAX || len != hdr + size)
            return false;
        out->payload = value + hdr;
        out->payload_len = (size_t)size;
    } else {
        uint64_t ids = (size + (UINT64_C(1) << (16 + 10 * (depth - 1))) - 1) >>
                       (16 + 10 * (depth - 1));
        if (!ids || ids > SF_PAGE_IDS || len != hdr + ids * 12)
            return false;
        out->payload = value + hdr;
        out->payload_len = (size_t)(ids * 12);
    }
    out->size = size;
    out->mtime = mtime;
    out->has_base = has_base;
    out->base = base;
    out->has_legacy_kill = has_legacy;
    out->legacy_kill = legacy;
    out->has_generation = has_generation;
    out->generation = generation;
    out->is_new = (flags & SF_VERSION_FLAG_NEW) != 0;
    out->kill_count = kill_count;
    if (kill_count)
        memcpy(out->kills, kills, kill_count * sizeof *kills);
    out->depth = depth;
    return true;
}

static uint8_t file_depth(uint64_t size)
{
    if (size <= SF_INLINE_MAX)
        return 0;
    uint8_t depth = 1;
    while (depth < SF_DEPTH_MAX && size > (UINT64_C(1) << (16 + 10 * depth)))
        depth++;
    return depth;
}

static SfId id_decode(const uint8_t *p)
{
    SfId id;
    id.origin = get_be32(p);
    id.oseq = get_be64(p + 4);
    return id;
}

static void id_encode(uint8_t *p, SfId id)
{
    put_be32(p, id.origin);
    put_be64(p + 4, id.oseq);
}

static bool id_hole(SfId id)
{
    return id.origin == 0 && id.oseq == 0;
}

static uint8_t dot_record_buf[SF_WAL_RECORD_MAX];

// Reads a chunk record by its dot id, checking its CRC, key (`c`), version
// and stamp. Returns a pointer into dot_record_buf.
static bool read_dot_chunk(SfIndex *index, SfId id, const uint8_t **value,
                           size_t *value_len)
{
    if (!index || !index->wal || index->wal->fd < 0 || id_hole(id))
        return false;
    int oi = origin_slot(index, id.origin);
    if (oi < 0 || !id.oseq || id.oseq > index->vv[oi] ||
        id.oseq > index->dot_cap[oi])
        return false;
    uint64_t entry = index->dots[oi][id.oseq - 1];
    if ((entry & SF_DOT_V3) == 0 || (entry & SF_DOT_CHUNK) == 0)
        return false;
    uint64_t off = entry & SF_DOT_OFFSET_MASK;
    if (!pread_all(index->wal->fd, dot_record_buf, SF_WAL_HEADER_V2,
                   off))
        return false;
    uint32_t key_len = get_be32(dot_record_buf + 16);
    uint32_t val_len = get_be32(dot_record_buf + 20);
    if (key_len != 1 || val_len > SF_CHUNK_SIZE)
        return false;
    size_t total = SF_WAL_HEADER_V2 + 1 + val_len;
    if (total > sizeof dot_record_buf ||
        !pread_all(index->wal->fd, dot_record_buf, total, off))
        return false;
    unsigned op = 0;
    const uint8_t *key = NULL, *val = NULL;
    size_t kl = 0, vl = 0;
    if (!sf_wal_parse_record(dot_record_buf, total, &op, NULL, &key, &kl,
                             &val, &vl) ||
        op != SF_WAL_PUT || kl != 1 || key[0] != 'c' ||
        dot_record_buf[4] != 3)
        return false;
    SfStamp stamp;
    sf_wal_record_stamp(dot_record_buf, &stamp);
    if (stamp.origin != id.origin || stamp.oseq != id.oseq)
        return false;
    if (value)
        *value = val;
    if (value_len)
        *value_len = vl;
    return true;
}

static bool read_page_ids(SfIndex *index, SfId id, SfId *ids)
{
    const uint8_t *v = NULL;
    size_t vl = 0;
    if (!read_dot_chunk(index, id, &v, &vl) || vl != SF_PAGE_IDS * 12)
        return false;
    for (unsigned i = 0; i < SF_PAGE_IDS; i++)
        ids[i] = id_decode(v + i * 12);
    return true;
}

static long dot_value_len(SfIndex *index, SfId id)
{
    if (!index || !index->wal || index->wal->fd < 0 || id_hole(id))
        return -1;
    int oi = origin_slot(index, id.origin);
    if (oi < 0 || !id.oseq || id.oseq > index->vv[oi] ||
        id.oseq > index->dot_cap[oi])
        return -1;
    uint64_t entry = index->dots[oi][id.oseq - 1];
    if ((entry & SF_DOT_V3) == 0 || (entry & SF_DOT_CHUNK) == 0)
        return -1;
    uint8_t header[24];
    if (!pread_all(index->wal->fd, header, sizeof header,
                   entry & SF_DOT_OFFSET_MASK) ||
        memcmp(header, "SFW1", 4) || header[4] != 3)
        return -1;
    return (long)get_be32(header + 20);
}

static SfId validate_levels[SF_DEPTH_MAX + 1][SF_PAGE_IDS];

static bool validate_data_id(SfIndex *index, SfId id, uint64_t bound)
{
    if (id_hole(id))
        return true;
    unsigned version = 0;
    bool chunk = false;
    if (!dot_lookup_kind(index, &(SfStamp){id.origin, id.oseq, 0}, &version,
                         NULL, &chunk) ||
        version != 3 || !chunk)
        return false;
    long len = dot_value_len(index, id);
    if (len < 0 || (uint64_t)len > bound)
        return false;
    return true;
}

static bool validate_page(SfIndex *index, SfId id, unsigned level,
                          uint64_t remaining)
{
    if (id_hole(id))
        return true;
    SfId *ids = validate_levels[level];
    if (!read_page_ids(index, id, ids))
        return false;
    if (level == 1) {
        uint64_t needed = (remaining + SF_CHUNK_SIZE - 1) / SF_CHUNK_SIZE;
        if (needed > SF_PAGE_IDS)
            return false;
        for (uint32_t j = 0; j < SF_PAGE_IDS; j++) {
            if (j < needed) {
                uint64_t rem = remaining - (uint64_t)j * SF_CHUNK_SIZE;
                if (rem > SF_CHUNK_SIZE)
                    rem = SF_CHUNK_SIZE;
                if (!validate_data_id(index, ids[j], rem))
                    return false;
            } else if (!id_hole(ids[j])) {
                return false;
            }
        }
        return true;
    }
    uint64_t child_cap = UINT64_C(1) << (16 + 10 * (level - 1));
    uint64_t needed = (remaining + child_cap - 1) / child_cap;
    if (needed > SF_PAGE_IDS)
        return false;
    for (uint32_t j = 0; j < SF_PAGE_IDS; j++) {
        if (j < needed) {
            uint64_t rem = remaining - (uint64_t)j * child_cap;
            if (rem > child_cap)
                rem = child_cap;
            if (!validate_page(index, ids[j], level - 1, rem))
                return false;
        } else if (!id_hole(ids[j])) {
            return false;
        }
    }
    return true;
}

static bool validate_version_tree(SfIndex *index, const SfVersion *ver)
{
    if (ver->depth == 0)
        return true;
    if (ver->size > SF_FILE_MAX || file_depth(ver->size) != ver->depth)
        return false;
    uint64_t cap_top =
        UINT64_C(1) << (16 + 10 * (ver->depth - 1));
    uint64_t top_count = (ver->size + cap_top - 1) / cap_top;
    if (!top_count || top_count > SF_PAGE_IDS ||
        ver->payload_len != top_count * 12)
        return false;
    for (uint64_t i = 0; i < top_count; i++) {
        SfId id = id_decode(ver->payload + i * 12);
        uint64_t rem = ver->size - i * cap_top;
        if (rem > cap_top)
            rem = cap_top;
        if (ver->depth == 1) {
            uint64_t bound = rem > SF_CHUNK_SIZE ? SF_CHUNK_SIZE : rem;
            if (!validate_data_id(index, id, bound))
                return false;
        } else if (!validate_page(index, id, ver->depth - 1, rem)) {
            return false;
        }
    }
    return true;
}

// Reads and validates the WAL record of one head into buf.
static bool read_head_record(SfIndex *index, const SfIndexSlot *slot,
                             const SfHead *head, uint8_t *buf, size_t cap,
                             const uint8_t **value, size_t *value_len)
{
    if (!index->wal || index->wal->fd < 0 || !head->rec_len ||
        head->rec_len < SF_WAL_HEADER ||
        head->rec_len > SF_WAL_RECORD_MAX || head->rec_len > cap ||
        !pread_all(index->wal->fd, buf, head->rec_len, head->rec_off))
        return false;
    unsigned op = 0;
    uint64_t seq = 0;
    const uint8_t *key = NULL, *val = NULL;
    size_t key_len = 0, val_len = 0;
    if (!sf_wal_parse_record(buf, head->rec_len, &op, &seq, &key, &key_len,
                             &val, &val_len))
        return false;
    SfStamp stamp;
    sf_wal_record_stamp(buf, &stamp);
    if (key_len != slot->key_len || val_len != head->val_len ||
        memcmp(key, slot_key(index, slot), key_len) ||
        stamp.origin != head->stamp.origin ||
        stamp.oseq != head->stamp.oseq ||
        stamp.lamport != head->stamp.lamport ||
        (head->kind == 3 ? buf[4] != 3 : buf[4] != 1 && buf[4] != 2))
        return false;
    if (op != SF_WAL_PUT)
        return false;
    if (value)
        *value = val;
    if (value_len)
        *value_len = val_len;
    return true;
}

// Reads the WAL record of one head and returns its file content (live heads,
// inline or legacy); large chunk trees are read by version_read_slice.
static bool load_head(SfIndex *index, const SfIndexSlot *slot,
                      const SfHead *head, const uint8_t **content,
                      size_t *content_len)
{
    if (!head->live || !ensure_read_buf(index))
        return false;
    const uint8_t *val = NULL;
    size_t val_len = 0;
    if (!read_head_record(index, slot, head, index->read_buf,
                          SF_WAL_RECORD_MAX, &val, &val_len))
        return false;
    if (head->kind == 2) {
        if (val_len != head->size)
            return false;
        if (content)
            *content = val;
        if (content_len)
            *content_len = val_len;
        return true;
    }
    if (head->kind != 3)
        return false;
    SfVersion ver;
    if (!decode_version(val, val_len, &ver) || ver.size != head->size ||
        ver.depth != 0)
        return false;
    if (content)
        *content = ver.payload;
    if (content_len)
        *content_len = ver.payload_len;
    return true;
}

static uint8_t version_buf[SF_WAL_RECORD_MAX];

// Reads a slice of a committed version (legacy inline, v3 inline or v3 chunk
// tree), checking every record it touches.
static int version_read_slice(SfIndex *index, const SfIndexSlot *slot,
                              const SfHead *head, uint64_t offset, void *buf,
                              size_t len, size_t *got)
{
    if (got)
        *got = 0;
    if (!head->live)
        return SF_INDEX_READ_MISSING;
    if (head->kind == 2) {
        const uint8_t *content = NULL;
        size_t clen = 0;
        if (!load_head(index, slot, head, &content, &clen))
            return SF_INDEX_READ_IO;
        size_t n = 0;
        if (offset < clen) {
            n = clen - (size_t)offset;
            if (n > len)
                n = len;
            if (n)
                memmove(buf, content + offset, n);
        }
        if (got)
            *got = n;
        return SF_INDEX_READ_OK;
    }
    if (head->kind != 3)
        return SF_INDEX_READ_IO;
    const uint8_t *val = NULL;
    size_t val_len = 0;
    if (!read_head_record(index, slot, head, version_buf, sizeof version_buf,
                          &val, &val_len))
        return SF_INDEX_READ_IO;
    SfVersion ver;
    if (!decode_version(val, val_len, &ver) || ver.size != head->size)
        return SF_INDEX_READ_IO;
    if (offset >= ver.size || len == 0) {
        return SF_INDEX_READ_OK;
    }
    uint64_t remaining = ver.size - offset;
    size_t want = len < remaining ? len : (size_t)remaining;
    size_t done = 0;
    uint8_t *out = buf;
    while (done < want) {
        uint64_t pos = offset + done;
        uint64_t ci = pos / SF_CHUNK_SIZE;
        size_t in_chunk = (size_t)(pos % SF_CHUNK_SIZE);
        size_t take = SF_CHUNK_SIZE - in_chunk;
        if (take > want - done)
            take = want - done;
        if (ver.depth == 0) {
            memcpy(out + done, ver.payload + pos, take);
            done += take;
            continue;
        }
        SfId id = {0, 0};
        uint64_t top_count = ver.payload_len / 12;
        if (ver.depth == 1) {
            if (ci < top_count)
                id = id_decode(ver.payload + ci * 12);
        } else {
            uint64_t top_idx = ci >> (10 * (ver.depth - 1));
            if (top_idx < top_count) {
                SfId cur = id_decode(ver.payload + top_idx * 12);
                unsigned level = ver.depth - 1;
                SfId ids[SF_PAGE_IDS];
                while (level > 1 && !id_hole(cur)) {
                    if (!read_page_ids(index, cur, ids))
                        return SF_INDEX_READ_IO;
                    cur = ids[(ci >> (10 * (level - 1))) % SF_PAGE_IDS];
                    level--;
                }
                if (!id_hole(cur)) {
                    if (!read_page_ids(index, cur, ids))
                        return SF_INDEX_READ_IO;
                    id = ids[ci % SF_PAGE_IDS];
                }
            }
        }
        if (id_hole(id)) {
            memset(out + done, 0, take);
        } else {
            const uint8_t *cv = NULL;
            size_t cvl = 0;
            if (!read_dot_chunk(index, id, &cv, &cvl))
                return SF_INDEX_READ_IO;
            for (size_t i = 0; i < take; i++) {
                size_t at = in_chunk + i;
                out[done + i] = at < cvl ? cv[at] : 0;
            }
        }
        done += take;
    }
    if (got)
        *got = done;
    return SF_INDEX_READ_OK;
}

// Reads the main head's record, checks CRC, key and stamp; value is the
// record value (for non-file keys too).
static bool slot_read(SfIndex *index, const SfIndexSlot *slot,
                      const uint8_t **value, size_t *value_len)
{
    if (!index->wal || index->wal->fd < 0 || !slot->rec_len ||
        slot->rec_len < SF_WAL_HEADER || slot->rec_len > SF_WAL_RECORD_MAX ||
        !ensure_read_buf(index) ||
        !pread_all(index->wal->fd, index->read_buf, slot->rec_len,
                   slot->rec_off))
        return false;
    unsigned op = 0;
    uint64_t seq = 0;
    const uint8_t *key = NULL, *val = NULL;
    size_t key_len = 0, val_len = 0;
    if (!sf_wal_parse_record(index->read_buf, slot->rec_len, &op, &seq, &key,
                             &key_len, &val, &val_len))
        return false;
    SfStamp stamp;
    sf_wal_record_stamp(index->read_buf, &stamp);
    if (key_len != slot->key_len || val_len != slot->val_len ||
        memcmp(key, slot_key(index, slot), key_len) ||
        stamp.origin != slot->origin || stamp.oseq != slot->oseq ||
        stamp.lamport != slot->lamport ||
        (slot->kind == 3 ? index->read_buf[4] != 3
                         : index->read_buf[4] != 1 &&
                               index->read_buf[4] != 2))
        return false;
    if (op == SF_WAL_DELETE) {
        if (slot->live || val_len)
            return false;
    } else if (op != SF_WAL_PUT || !slot->live) {
        return false;
    }
    if (value)
        *value = val;
    if (value_len)
        *value_len = val_len;
    return true;
}

// FNV-1a: keys are short paths; one multiply per byte, no table.
static uint32_t key_hash(const SfIndex *index, const uint8_t *key, size_t len)
{
    uint32_t h = UINT32_C(2166136261);
    for (size_t i = 0; i < len; i++)
        h = (h ^ key[i]) * UINT32_C(16777619);
    return h % index->hash_cap;
}

// Bucket holding key, or the empty bucket where it belongs.
static uint32_t *hash_bucket(SfIndex *index, const uint8_t *key, size_t len)
{
    uint32_t i = key_hash(index, key, len);
    while (index->hash[i]) {
        const SfIndexSlot *slot = &index->slots[index->hash[i] - 1];
        if (slot->key_len == len && !memcmp(slot_key(index, slot), key, len))
            break;
        i = i + 1 == index->hash_cap ? 0 : i + 1;
    }
    return &index->hash[i];
}

static SfIndexSlot *find_slot(SfIndex *index, const uint8_t *key,
                              size_t key_len)
{
    if (!index->hash_cap)
        return NULL;
    uint32_t n = *hash_bucket(index, key, key_len);
    return n ? &index->slots[n - 1] : NULL;
}

enum { SF_INDEX_MAGIC = UINT32_C(0x53464958) }; // "SFIX"

uint64_t sf_index_default_mem(void)
{
    uint64_t ram = 0;
#ifdef _WIN32
    if (!os_phys_mem(&ram))
        ram = 0;
#else
    long pages = sysconf(_SC_PHYS_PAGES), page = sysconf(_SC_PAGESIZE);
    if (pages > 0 && page > 0)
        ram = (uint64_t)pages * (uint64_t)page;
#endif
    if (!ram)
        ram = UINT64_C(512) * 1024 * 1024;
    uint64_t cap = ram / 4;
#if SIZE_MAX <= UINT32_MAX
    if (cap > UINT64_C(1) * 1024 * 1024 * 1024)
        cap = UINT64_C(1) * 1024 * 1024 * 1024;
#endif
    if (cap < UINT64_C(64) * 1024 * 1024)
        cap = UINT64_C(64) * 1024 * 1024;
    return cap;
}

void sf_index_free(SfIndex *index)
{
    if (!index || index->magic != SF_INDEX_MAGIC)
        return;
    uint64_t cap = index->mem_cap;
    for (uint32_t i = 0; i < index->entry_count; i++)
        free(index->slots[i].heads);
    free(index->slots);
    free(index->hash);
    free(index->keys);
    free(index->read_buf);
    free(index->list);
    free(index->list_stage);
    free(index->derived);
    for (uint32_t i = 0; i < SF_INDEX_ORIGINS_MAX; i++)
        free(index->dots[i]);
    if (index->sessions) {
        for (unsigned i = 0; i < SF_SESSIONS; i++) {
            SfSession *ss = &index->sessions[i];
            free(ss->buf);
            free(ss->top);
            for (uint32_t p = 0; p < ss->page_count; p++)
                free(ss->pages[p]);
            free(ss->pages);
            free(ss->page_hash);
        }
        free(index->sessions);
    }
    memset(index, 0, sizeof *index);
    index->magic = SF_INDEX_MAGIC;
    index->mem_cap = cap;
    index->alloc_fail_at = -1;
}

void sf_index_init_mem(SfIndex *index, uint64_t cap)
{
    if (!index)
        return;
    sf_index_free(index);
    memset(index, 0, sizeof *index);
    index->magic = SF_INDEX_MAGIC;
    index->mem_cap = cap ? cap : sf_index_default_mem();
    index->alloc_fail_at = -1;
    index->gc_candidate = UINT64_MAX; // standalone: no peer can resurrect a key
}

void sf_index_init(SfIndex *index)
{
    sf_index_init_mem(index, 0);
}

void sf_index_set_alloc_fail(SfIndex *index, int fail_at)
{
    if (index)
        index->alloc_fail_at = fail_at;
}

static void *index_alloc(SfIndex *index, size_t bytes)
{
    if (index->alloc_fail_at == 0)
        return NULL;
    if (index->alloc_fail_at > 0)
        index->alloc_fail_at--;
    return malloc(bytes);
}

static void *index_calloc(SfIndex *index, size_t count, size_t size)
{
    if (index->alloc_fail_at == 0)
        return NULL;
    if (index->alloc_fail_at > 0)
        index->alloc_fail_at--;
    return calloc(count, size);
}

static void *index_realloc(SfIndex *index, void *ptr, size_t bytes)
{
    if (index->alloc_fail_at == 0)
        return NULL;
    if (index->alloc_fail_at > 0)
        index->alloc_fail_at--;
    return realloc(ptr, bytes);
}

static bool index_charge(SfIndex *index, uint64_t bytes)
{
    if (!index || bytes > index->mem_cap ||
        index->mem_used > index->mem_cap - bytes)
        return false;
    index->mem_used += bytes;
    return true;
}

static void index_uncharge(SfIndex *index, uint64_t bytes)
{
    if (index && index->mem_used >= bytes)
        index->mem_used -= bytes;
}

static uint64_t index_mem_for(uint32_t slots, uint32_t hash, uint32_t keys)
{
    return (uint64_t)slots * sizeof(SfIndexSlot) +
           (uint64_t)hash * sizeof(uint32_t) + keys;
}

static uint64_t index_base_mem(const SfIndex *index)
{
    return index_mem_for(index->slot_cap, index->hash_cap, index->key_cap);
}

static uint64_t index_other_mem(const SfIndex *index)
{
    return index->mem_used - index_base_mem(index);
}

// Grow one origin's dot array (oseq-1 indexed) by doubling, under the cap.
static bool dot_reserve(SfIndex *index, int oi, uint64_t oseq)
{
    if (oi < 0 || oseq == 0 || oseq > UINT32_MAX)
        return false;
    uint32_t cap = index->dot_cap[oi];
    while (cap < oseq) {
        if (cap > UINT32_MAX / 2)
            return false;
        cap = cap ? cap * 2 : 8;
    }
    if (cap == index->dot_cap[oi])
        return true;
    uint64_t delta = (uint64_t)(cap - index->dot_cap[oi]) * sizeof(uint64_t);
#if SIZE_MAX <= UINT32_MAX
    if ((uint64_t)cap > SIZE_MAX / sizeof(uint64_t))
        return false;
#endif
    if (index->mem_used + delta > index->mem_cap)
        return false;
    uint64_t *grown = index_alloc(index, (size_t)cap * sizeof *grown);
    if (!grown)
        return false;
    if (index->dots[oi])
        memcpy(grown, index->dots[oi],
               (size_t)index->dot_cap[oi] * sizeof *grown);
    free(index->dots[oi]);
    index->dots[oi] = grown;
    index->dot_cap[oi] = cap;
    index->mem_used += delta;
    return true;
}

// Grow one slot's head list by doubling, under the cap.
static bool heads_reserve(SfIndex *index, SfIndexSlot *slot, uint32_t need)
{
    if (need <= slot->head_cap)
        return true;
    uint32_t cap = slot->head_cap;
    while (cap < need) {
        if (cap > UINT32_MAX / 2)
            return false;
        cap = cap ? cap * 2 : 2;
    }
    uint64_t delta = (uint64_t)(cap - slot->head_cap) * sizeof(SfHead);
#if SIZE_MAX <= UINT32_MAX
    if ((uint64_t)cap > SIZE_MAX / sizeof(SfHead))
        return false;
#endif
    if (index->mem_used + delta > index->mem_cap)
        return false;
    SfHead *grown = index_alloc(index, (size_t)cap * sizeof *grown);
    if (!grown)
        return false;
    if (slot->heads)
        memcpy(grown, slot->heads, (size_t)slot->head_count * sizeof *grown);
    free(slot->heads);
    slot->heads = grown;
    slot->head_cap = cap;
    index->mem_used += delta;
    return true;
}

// Grows the slot, hash and key arrays (by doubling) so `need_slots` and
// `need_keys` fit under the memory cap. All or nothing.
static bool index_reserve(SfIndex *index, uint32_t need_slots,
                          uint32_t need_keys)
{
    uint32_t slot_cap = index->slot_cap, key_cap = index->key_cap;
    if (need_slots > UINT32_MAX / 2 || need_keys > UINT32_MAX / 2)
        return false;
    while (slot_cap < need_slots)
        slot_cap = slot_cap ? slot_cap * 2 : 8;
    bool slots_grow = slot_cap != index->slot_cap;
    uint32_t hash_cap = slots_grow ? slot_cap * 2 : index->hash_cap;
    while (key_cap < need_keys)
        key_cap = key_cap ? key_cap * 2 : 256;
    if (!slots_grow && key_cap == index->key_cap)
        return true;
    uint64_t other = index_other_mem(index);
#if SIZE_MAX <= UINT32_MAX
    if ((uint64_t)slot_cap > SIZE_MAX / sizeof(SfIndexSlot) ||
        (uint64_t)hash_cap > SIZE_MAX / sizeof(uint32_t))
        return false;
#endif
    if (index_mem_for(slot_cap, hash_cap, key_cap) + other > index->mem_cap)
        return false;
    SfIndexSlot *new_slots = NULL;
    uint32_t *new_hash = NULL;
    uint8_t *new_keys = NULL;
    if (slots_grow) {
        new_slots = index_alloc(index, (size_t)slot_cap * sizeof *new_slots);
        new_hash = index_alloc(index, (size_t)hash_cap * sizeof *new_hash);
        if (!new_slots || !new_hash)
            goto fail;
    }
    if (key_cap != index->key_cap) {
        new_keys = index_alloc(index, key_cap);
        if (!new_keys)
            goto fail;
    }
    if (slots_grow) {
        if (index->entry_count)
            memcpy(new_slots, index->slots,
                   (size_t)index->entry_count * sizeof *new_slots);
        memset(new_hash, 0, (size_t)hash_cap * sizeof *new_hash);
        free(index->slots);
        free(index->hash);
        index->slots = new_slots;
        index->hash = new_hash;
        index->slot_cap = slot_cap;
        index->hash_cap = hash_cap;
        for (uint32_t i = 0; i < index->entry_count; i++) {
            const SfIndexSlot *slot = &index->slots[i];
            uint32_t h = key_hash(index, slot_key(index, slot), slot->key_len);
            while (index->hash[h])
                h = h + 1 == index->hash_cap ? 0 : h + 1;
            index->hash[h] = i + 1;
        }
    }
    if (new_keys) {
        if (index->key_used)
            memcpy(new_keys, index->keys, index->key_used);
        free(index->keys);
        index->keys = new_keys;
        index->key_cap = key_cap;
    }
    index->mem_used = index_mem_for(index->slot_cap, index->hash_cap,
                                    index->key_cap) + other;
    return true;
fail:
    free(new_slots);
    free(new_hash);
    free(new_keys);
    return false;
}

// Could an index with these live counts fit at all under the cap?
static bool index_mem_fits(const SfIndex *index, uint32_t slots,
                           uint32_t keys)
{
    uint32_t slot_cap = index->slot_cap, key_cap = index->key_cap;
    while (slot_cap < slots) {
        if (slot_cap > UINT32_MAX / 2)
            return false;
        slot_cap = slot_cap ? slot_cap * 2 : 8;
    }
    while (key_cap < keys) {
        if (key_cap > UINT32_MAX / 2)
            return false;
        key_cap = key_cap ? key_cap * 2 : 256;
    }
    uint64_t need = index_mem_for(slot_cap, slot_cap * 2, key_cap) +
                    index_other_mem(index);
    return need <= index->mem_cap;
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
        index->dots[i] = NULL;
        index->dot_cap[i] = 0;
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

static void put_be32(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)(value >> 24);
    p[1] = (uint8_t)(value >> 16);
    p[2] = (uint8_t)(value >> 8);
    p[3] = (uint8_t)value;
}

static void put_be64(uint8_t *p, uint64_t value)
{
    put_be32(p, (uint32_t)(value >> 32));
    put_be32(p + 4, (uint32_t)value);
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
            index->mem_used -=
                (uint64_t)slot.head_cap * sizeof(SfHead);
            free(slot.heads);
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
    if (index->hash_cap)
        memset(index->hash, 0, (size_t)index->hash_cap * sizeof *index->hash);
    for (uint32_t i = 0; i < used; i++) {
        const SfIndexSlot *slot = &index->slots[i];
        uint32_t h = key_hash(index, slot_key(index, slot), slot->key_len);
        while (index->hash[h])
            h = h + 1 == index->hash_cap ? 0 : h + 1;
        index->hash[h] = i + 1;
    }
}

// Room for `keys` more keys of key_bytes in all after compaction at horizon
// (O(n) only when the current capacity does not fit).
static bool room_for_keys(const SfIndex *index, uint64_t keys,
                          uint64_t key_bytes, uint64_t horizon)
{
    if (index->entry_count + keys <= UINT32_MAX &&
        index->key_used + key_bytes <= UINT32_MAX &&
        index_mem_fits(index, index->entry_count + (uint32_t)keys,
                       index->key_used + (uint32_t)key_bytes))
        return true;
    uint64_t count = 0, bytes = 0;
    for (uint32_t i = 0; i < index->entry_count; i++) {
        if (!droppable(&index->slots[i], horizon)) {
            count++;
            bytes += index->slots[i].key_len;
        }
    }
    if (count + keys > UINT32_MAX || bytes + key_bytes > UINT32_MAX)
        return false;
    return index_mem_fits(index, (uint32_t)(count + keys),
                          (uint32_t)(bytes + key_bytes));
}

static bool room_for_key(const SfIndex *index, size_t key_len, uint64_t horizon)
{
    return room_for_keys(index, 1, key_len, horizon);
}
static uint32_t grow_cap(uint32_t cap, uint64_t need, uint32_t first)
{
    if (!cap)
        cap = first;
    while (cap < need) {
        if (cap > UINT32_MAX / 2)
            return 0;
        cap *= 2;
    }
    return cap;
}

// Projected memory for adding one record to key, after optionally dropping
// tombstones at horizon. origin/oseq is the record's dot (oseq 0: next local
// write; origin 0 also means next local write).
static bool can_fit_record(const SfIndex *index, const uint8_t *key,
                           size_t key_len, bool add_head, uint32_t origin,
                           uint64_t oseq, bool compact, uint64_t horizon)
{
    const SfIndexSlot *target = find_slot((SfIndex *)index, key, key_len);
    bool add_slot = target == NULL;
    int oi = origin ? origin_slot(index, origin) : -1;
    uint64_t need_oseq = oseq;
    if (!origin) {
        int self = index->self ? origin_slot(index, index->self) : -1;
        if (self >= 0) {
            oi = self;
            need_oseq = index->vv[self] + 1;
        } else {
            need_oseq = 1;
        }
    }
    uint64_t head_growth = 0;
    if (target && add_head) {
        uint32_t cap = target->head_cap;
        uint32_t need = target->head_count + 1;
        if (need > cap)
            cap = grow_cap(cap, need, 2);
        if (!cap)
            return false;
        head_growth = (uint64_t)(cap - target->head_cap) * sizeof(SfHead);
    }
    uint64_t new_slot_heads = add_slot ? (uint64_t)2 * sizeof(SfHead) : 0;
    uint64_t dot_delta = 0;
    if (oi >= 0) {
        uint32_t cap = index->dot_cap[oi];
        if (need_oseq > 0) {
            uint32_t next = grow_cap(cap, need_oseq, 8);
            if (!next)
                return false;
            dot_delta = (uint64_t)(next - cap) * sizeof(uint64_t);
        }
    } else if (need_oseq > 0) {
        uint32_t cap = grow_cap(0, need_oseq, 8);
        if (!cap)
            return false;
        dot_delta = (uint64_t)cap * sizeof(uint64_t);
    }
    if (!compact) {
        uint32_t slots = index->entry_count + (add_slot ? 1u : 0u);
        uint64_t keys = (uint64_t)index->key_used +
                        (add_slot ? key_len : 0);
        uint32_t slot_cap = grow_cap(index->slot_cap, slots, 8);
        if (!slot_cap || slot_cap > UINT32_MAX / 2)
            return false;
        uint32_t hash_cap = slot_cap * 2;
        uint32_t key_cap = grow_cap(index->key_cap, keys, 256);
        if (!key_cap)
            return false;
        uint64_t total = index_mem_for(slot_cap, hash_cap, key_cap) +
                         index_other_mem(index) + head_growth +
                         new_slot_heads + dot_delta;
        return total <= index->mem_cap;
    }
    uint64_t slots = 0, keys = 0, heads_mem = 0, current_heads = 0;
    for (uint32_t i = 0; i < index->entry_count; i++) {
        const SfIndexSlot *slot = &index->slots[i];
        current_heads += (uint64_t)slot->head_cap * sizeof(SfHead);
        if (slot != target && droppable(slot, horizon))
            continue;
        slots++;
        keys += slot->key_len;
        heads_mem += (uint64_t)slot->head_cap * sizeof(SfHead);
    }
    if (add_slot) {
        slots++;
        keys += key_len;
        heads_mem += new_slot_heads;
    }
    heads_mem += head_growth;
    uint32_t slot_cap = grow_cap(index->slot_cap, (uint32_t)slots, 8);
    if (!slot_cap || slot_cap > UINT32_MAX / 2)
        return false;
    uint32_t hash_cap = slot_cap * 2;
    uint32_t key_cap = grow_cap(index->key_cap, keys, 256);
    if (!key_cap)
        return false;
    uint64_t current_dots = 0, dot_mem = 0;
    for (uint32_t i = 0; i < index->origin_count; i++) {
        uint32_t cap = index->dot_cap[i];
        current_dots += (uint64_t)cap * sizeof(uint64_t);
        if ((int)i == oi && need_oseq > 0)
            cap = grow_cap(cap, need_oseq, 8);
        dot_mem += (uint64_t)cap * sizeof(uint64_t);
    }
    if (oi < 0 && need_oseq > 0)
        dot_mem += dot_delta;
    uint64_t base_cur = index_mem_for(index->slot_cap, index->hash_cap,
                                      index->key_cap);
    uint64_t other = index->mem_used;
    uint64_t accounted = base_cur + current_heads + current_dots;
    uint64_t nonindex = other > accounted ? other - accounted : 0;
    uint64_t total = index_mem_for(slot_cap, hash_cap, key_cap) + heads_mem +
                     dot_mem + nonindex;
    return total <= index->mem_cap;
}

static bool can_fit_now_or_compacted(const SfIndex *index,
                                     const uint8_t *key, size_t key_len,
                                     bool add_head, uint32_t origin,
                                     uint64_t oseq)
{
    uint64_t horizon = index->gc_candidate > index->gc_horizon
                           ? index->gc_candidate
                           : index->gc_horizon;
    if (can_fit_record(index, key, key_len, add_head, origin, oseq, false,
                       horizon))
        return true;
    return can_fit_record(index, key, key_len, add_head, origin, oseq, true,
                          horizon);
}

static void kill_base(SfIndexSlot *slot, const SfStamp *base, unsigned format)
{
    if (format == 2) {
        slot_set_v2_kill(slot, base);
        int vi = slot_find_v2_head(slot);
        if (vi >= 0 && stamp_le_lamport_origin(&slot->heads[vi].stamp, base))
            slot_remove_head(slot, (uint32_t)vi);
        return;
    }
    int hi = slot_find_head(slot, base);
    if (hi >= 0)
        slot_remove_head(slot, (uint32_t)hi);
}

// Inserts an empty slot (heads allocated separately) and returns it.
static SfIndexSlot *slot_insert(SfIndex *index, const uint8_t *key,
                                size_t key_len, SfHead *heads)
{
    SfIndexSlot *slot = &index->slots[index->entry_count];
    memset(slot, 0, sizeof *slot);
    slot->key_off = index->key_used;
    slot->key_len = (uint32_t)key_len;
    memcpy(index->keys + index->key_used, key, key_len);
    index->key_used += (uint32_t)key_len;
    slot->heads = heads;
    slot->head_cap = 2;
    index->entry_count++;
    *hash_bucket(index, key, key_len) = index->entry_count;
    index->mem_used += (uint64_t)slot->head_cap * sizeof(SfHead);
    return slot;
}

static bool alloc_initial_heads(SfIndex *index, SfHead **out)
{
    uint64_t delta = (uint64_t)2 * sizeof(SfHead);
    if (index->mem_used + delta > index->mem_cap)
        return false;
    SfHead *heads = index_alloc(index, (size_t)delta);
    if (!heads)
        return false;
    *out = heads;
    return true;
}

static SfHead make_head(const SfStamp *stamp, unsigned op, size_t value_len,
                        uint64_t rec_off, uint32_t rec_len, uint64_t size,
                        uint64_t mtime, uint8_t kind)
{
    SfHead h;
    memset(&h, 0, sizeof h);
    h.stamp = *stamp;
    h.rec_off = rec_off;
    h.rec_len = rec_len;
    h.val_len = (uint32_t)value_len;
    h.size = op == SF_WAL_PUT ? size : 0;
    h.mtime = op == SF_WAL_PUT ? mtime : 0;
    h.kind = kind;
    h.live = op == SF_WAL_PUT;
    return h;
}

// Legacy v1/v2 record: one LWW head for metadata keys, a v2 head beside any
// v3 heads for files.
static bool apply_v2(SfIndex *index, unsigned op, uint64_t seq,
                     const SfStamp *stamp, const uint8_t *key, size_t key_len,
                     const uint8_t *value, size_t value_len, uint64_t rec_off,
                     uint32_t rec_len, ApplyReserve *reserve)
{
    (void)value;
    bool live = op == SF_WAL_PUT;
    if ((value_len && !value) || !valid_key(key, key_len))
        return false;
    SfIndexSlot *slot = find_slot(index, key, key_len);
    SfHead h = make_head(stamp, op, value_len, rec_off, rec_len,
                         live ? value_len : 0, 0, 2);
    if (!slot) {
        if (!live && stamp->lamport <= index->gc_horizon) {
            raise_watermark(index, stamp->lamport);
            index->last_seq = seq;
            return true;
        }
        if (!index_mem_fits(index, index->entry_count + 1,
                            index->key_used + (uint32_t)key_len))
            compact_slots(index);
        if (!index_reserve(index, index->entry_count + 1,
                           index->key_used + (uint32_t)key_len))
            return false;
        SfHead *heads = reserve ? reserve->heads : NULL;
        if (heads) {
            if (reserve)
                reserve->heads = NULL;
        } else if (!alloc_initial_heads(index, &heads)) {
            return false;
        }
        slot = slot_insert(index, key, key_len, heads);
        slot_add_head(slot, &h);
        if (key[0] == 'd')
            slot_bump_generation(slot, stamp);
        if (!live)
            raise_watermark(index, stamp->lamport);
        index->last_seq = seq;
        return true;
    }
    if (slot->has_v2_kill &&
        stamp_le_lamport_origin(stamp, &slot->v2_kill)) {
        index->last_seq = seq; // a v3 base already killed this v2 stamp
        return true;
    }
    if (key[0] != 'p') {
        // Directories, tags and edges are last-writer-wins: one head, the
        // highest stamp, whether it came from a v2 or v3 record.
        if (slot->head_count &&
            !(stamp->lamport > slot->heads[0].stamp.lamport ||
              (stamp->lamport == slot->heads[0].stamp.lamport &&
               stamp->origin > slot->heads[0].stamp.origin))) {
            index->last_seq = seq;
            return true;
        }
        slot->heads[0] = h;
        slot->head_count = 1;
        slot_refresh(slot);
        if (key[0] == 'd')
            slot_bump_generation(slot, stamp);
        if (!live)
            raise_watermark(index, stamp->lamport);
        index->last_seq = seq;
        return true;
    }
    int vi = slot_find_v2_head(slot);
    if (vi >= 0) {
        SfHead *old = &slot->heads[vi];
        if (!(stamp->lamport > old->stamp.lamport ||
              (stamp->lamport == old->stamp.lamport &&
               stamp->origin > old->stamp.origin))) {
            index->last_seq = seq;
            return true;
        }
        *old = h;
        slot_refresh(slot);
    } else {
        if (!heads_reserve(index, slot, slot->head_count + 1))
            return false;
        slot_add_head(slot, &h);
    }
    if (!live)
        raise_watermark(index, stamp->lamport);
    index->last_seq = seq;
    return true;
}

static void key_from_path(uint8_t *key, uint8_t kind, const uint8_t *path,
                          size_t path_len, size_t *key_len)
{
    key[0] = kind;
    memcpy(key + 1, path, path_len);
    *key_len = path_len + 1;
}

// v3 commit (PUT p/path or d/path, with optional legacy kill and atomic
// rename kills) or delete (DELETE p/path, with optional base and kill).
static bool apply_v3(SfIndex *index, unsigned op, uint64_t seq,
                     const SfStamp *stamp, const uint8_t *key, size_t key_len,
                     const uint8_t *value, size_t value_len, uint64_t rec_off,
                     uint32_t rec_len, ApplyReserve *reserve)
{
    if ((op != SF_WAL_PUT && op != SF_WAL_DELETE) || !key_len)
        return false;
    if (op == SF_WAL_PUT && key_len == 1 && key[0] == 'c') {
        if (value_len > SF_CHUNK_SIZE || (value_len && !value))
            return false;
        index->last_seq = seq;
        return true;
    }
    bool dir_key = key[0] == 'd';
    if ((!dir_key && key[0] != 'p') || (op == SF_WAL_DELETE && dir_key) ||
        !valid_key(key, key_len))
        return false;
    SfVersion ver;
    memset(&ver, 0, sizeof ver);
    bool has_base = false, has_legacy = false;
    SfStamp base = {0, 0, 0}, legacy = {0, 0, 0};
    if (op == SF_WAL_PUT) {
        if (!value || !decode_version(value, value_len, &ver))
            return false;
        if (dir_key ? ver.size || ver.depth
                    : !validate_version_tree(index, &ver))
            return false;
        has_base = ver.has_base;
        base = ver.base;
        has_legacy = ver.has_legacy_kill;
        legacy = ver.legacy_kill;
    } else {
        if (value_len == 40 && value) {
            has_base = has_legacy = true;
            base.origin = get_be32(value);
            base.oseq = get_be64(value + 4);
            base.lamport = get_be64(value + 12);
            legacy.origin = get_be32(value + 20);
            legacy.oseq = get_be64(value + 24);
            legacy.lamport = get_be64(value + 32);
        } else if (value_len == 20 && value) {
            has_base = true;
            base.origin = get_be32(value);
            base.oseq = get_be64(value + 4);
            base.lamport = get_be64(value + 12);
        } else if (value_len != 0) {
            return false;
        }
        ver.size = 0;
        ver.mtime = 0;
    }
    unsigned base_format = 0;
    if (has_base && !dot_lookup(index, &base, &base_format, NULL))
        return false; // fail closed: base dot not replayed
    unsigned kill_format[SF_RENAME_KILLS_MAX] = {0};
    for (uint8_t i = 0; i < ver.kill_count; i++)
        if (!dot_lookup(index, &ver.kills[i].base, &kill_format[i], NULL))
            return false;
    SfHead h = make_head(stamp, op, value_len, rec_off, rec_len, ver.size,
                         ver.mtime, 3);
    SfIndexSlot *slot = find_slot(index, key, key_len);
    bool dir_win = true;
    if (!slot) {
        if (!index_mem_fits(index, index->entry_count + 1,
                            index->key_used + (uint32_t)key_len))
            compact_slots(index);
        if (!index_reserve(index, index->entry_count + 1,
                           index->key_used + (uint32_t)key_len))
            return false;
        SfHead *heads = reserve ? reserve->heads : NULL;
        if (heads) {
            if (reserve)
                reserve->heads = NULL;
        } else if (!alloc_initial_heads(index, &heads)) {
            return false;
        }
        slot = slot_insert(index, key, key_len, heads);
    } else if (dir_key) {
        dir_win = !slot->head_count || head_cmp(&h, &slot->heads[0]) < 0;
    } else if (!heads_reserve(index, slot, slot->head_count + 1)) {
        return false;
    }
    if (has_legacy)
        slot_set_v2_kill(slot, &legacy);
    if (ver.has_generation)
        slot_bump_generation(slot, &ver.generation);
    if (dir_key) {
        if (dir_win) {
            slot->heads[0] = h;
            slot->head_count = 1;
            slot_refresh(slot);
        }
    } else {
        if (has_base)
            kill_base(slot, &base, base_format);
        slot_add_head(slot, &h);
    }
    if (op == SF_WAL_DELETE || dir_key || ver.is_new || ver.kill_count)
        slot_bump_generation(slot, stamp);
    if (op == SF_WAL_DELETE)
        raise_watermark(index, stamp->lamport);
    for (uint8_t i = 0; i < ver.kill_count; i++) {
        uint8_t kkey[SF_WAL_KEY_MAX];
        size_t kkey_len = 0;
        key_from_path(kkey, ver.kills[i].kind, ver.kills[i].path,
                      ver.kills[i].path_len, &kkey_len);
        SfIndexSlot *kslot = find_slot(index, kkey, kkey_len);
        if (!kslot) {
            // Compaction turns a killed old-name record into NOOP; rebuild
            // its slot so replay can apply the rename tombstone.
            if (!index_mem_fits(index, index->entry_count + 1,
                                index->key_used + (uint32_t)kkey_len))
                compact_slots(index);
            if (!index_reserve(index, index->entry_count + 1,
                               index->key_used + (uint32_t)kkey_len))
                return false;
            SfHead *kheads = reserve ? reserve->kill_heads[i] : NULL;
            if (kheads) {
                if (reserve)
                    reserve->kill_heads[i] = NULL;
            } else if (!alloc_initial_heads(index, &kheads)) {
                return false;
            }
            kslot = slot_insert(index, kkey, kkey_len, kheads);
        }
        SfHead tomb = make_head(stamp, SF_WAL_DELETE, 0, rec_off, rec_len, 0,
                                0, 3);
        tomb.kind = 4; // tombstone from an atomic rename record
        if (ver.kills[i].kind == 'd') {
            if (!kslot->head_count ||
                head_cmp(&tomb, &kslot->heads[0]) < 0) {
                kslot->heads[0] = tomb;
                kslot->head_count = 1;
                slot_refresh(kslot);
            }
            if (kill_format[i] == 2)
                slot_set_v2_kill(kslot, &ver.kills[i].base);
        } else {
            if (!heads_reserve(index, kslot, kslot->head_count + 1))
                return false;
            kill_base(kslot, &ver.kills[i].base, kill_format[i]);
            slot_add_head(kslot, &tomb);
        }
        slot_bump_generation(kslot, stamp);
        raise_watermark(index, stamp->lamport);
    }
    index->last_seq = seq;
    return true;
}

static bool apply_internal(SfIndex *index, unsigned op, uint64_t seq,
                           unsigned version, const SfStamp *stamp,
                           const uint8_t *key, size_t key_len,
                           const uint8_t *value, size_t value_len,
                           uint64_t rec_off, uint32_t rec_len,
                           ApplyReserve *reserve)
{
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
    bool new_origin = origin_slot(index, stamp->origin) < 0;
    int i = ensure_origin(index, stamp->origin);
    if (i < 0 || stamp->oseq != index->vv[i] + 1)
        return false;
    if (!dot_reserve(index, i, stamp->oseq)) {
        if (new_origin && index->origin_count)
            index->origin_count--;
        return false;
    }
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
    if (op != SF_WAL_NOOP) {
        bool ok = version == 3
                      ? apply_v3(index, op, seq, stamp, key, key_len, value,
                                 value_len, rec_off, rec_len, reserve)
                      : apply_v2(index, op, seq, stamp, key, key_len, value,
                                 value_len, rec_off, rec_len, reserve);
        if (!ok)
            return false;
    }
    bool chunk = version == 3 && op == SF_WAL_PUT && key_len == 1 &&
                 key && key[0] == 'c';
    index->dots[i][stamp->oseq - 1] =
        (rec_off & SF_DOT_OFFSET_MASK) |
        (version == 3 ? SF_DOT_V3 : 0) | (chunk ? SF_DOT_CHUNK : 0);
    index->vv[i] = stamp->oseq;
    if (stamp->lamport > index->lamport)
        index->lamport = stamp->lamport;
    index->last_seq = seq;
    return true;
}

bool sf_index_apply(void *ctx, unsigned op, uint64_t seq, unsigned version,
                    const SfStamp *stamp, const uint8_t *key, size_t key_len,
                    const uint8_t *value, size_t value_len, uint64_t rec_off,
                    uint32_t rec_len)
{
    return apply_internal(ctx, op, seq, version, stamp, key, key_len, value,
                          value_len, rec_off, rec_len, NULL);
}

typedef struct {
    SfIndex *index;
    bool reclaim, failed;
    uint8_t *reach[SF_INDEX_ORIGINS_MAX];
} CompactCtx;

static bool head_has_stamp(const SfIndexSlot *slot, const SfStamp *stamp,
                           unsigned kind)
{
    if (!slot)
        return false;
    for (uint32_t i = 0; i < slot->head_count; i++) {
        const SfHead *h = &slot->heads[i];
        if (h->kind == kind && h->stamp.origin == stamp->origin &&
            h->stamp.oseq == stamp->oseq &&
            h->stamp.lamport == stamp->lamport)
            return true;
    }
    return false;
}

static bool mark_dot(CompactCtx *c, SfId id)
{
    if (id_hole(id))
        return true;
    SfIndex *index = c->index;
    int oi = origin_slot(index, id.origin);
    if (oi < 0 || !id.oseq || id.oseq > index->vv[oi] ||
        id.oseq > index->dot_cap[oi] || !c->reach[oi])
        return false;
    c->reach[oi][id.oseq - 1] = 1;
    return true;
}

static bool mark_page(CompactCtx *c, SfId id, unsigned level)
{
    if (id_hole(id))
        return true;
    SfId ids[SF_PAGE_IDS];
    if (!mark_dot(c, id) || !read_page_ids(c->index, id, ids))
        return false;
    if (level == 1) {
        for (uint32_t j = 0; j < SF_PAGE_IDS; j++)
            if (!mark_dot(c, ids[j]))
                return false;
        return true;
    }
    for (uint32_t j = 0; j < SF_PAGE_IDS; j++)
        if (!mark_page(c, ids[j], level - 1))
            return false;
    return true;
}

static bool mark_tree(CompactCtx *c, const SfVersion *ver)
{
    if (ver->depth == 0)
        return true;
    uint64_t top_count = ver->payload_len / 12;
    for (uint64_t i = 0; i < top_count; i++) {
        SfId id = id_decode(ver->payload + i * 12);
        if (id_hole(id))
            continue;
        if (ver->depth == 1 ? !mark_dot(c, id)
                            : !mark_page(c, id, ver->depth - 1))
            return false;
    }
    return true;
}

static bool mark_record_tree(CompactCtx *c, const SfHead *head)
{
    SfIndex *index = c->index;
    if (!index->wal || index->wal->fd < 0 || !head->rec_len ||
        head->rec_len < SF_WAL_HEADER_V2 ||
        head->rec_len > SF_WAL_RECORD_MAX ||
        !pread_all(index->wal->fd, index->read_buf, head->rec_len,
                   head->rec_off))
        return false;
    unsigned op = 0;
    const uint8_t *value = NULL;
    size_t value_len = 0;
    if (!sf_wal_parse_record(index->read_buf, head->rec_len, &op, NULL, NULL,
                             NULL, &value, &value_len) ||
        op != SF_WAL_PUT)
        return false;
    SfStamp stamp;
    sf_wal_record_stamp(index->read_buf, &stamp);
    if (stamp.origin != head->stamp.origin ||
        stamp.oseq != head->stamp.oseq ||
        stamp.lamport != head->stamp.lamport)
        return false;
    SfVersion ver;
    return decode_version(value, value_len, &ver) && mark_tree(c, &ver);
}

static bool prepare_reachable(CompactCtx *c)
{
    SfIndex *index = c->index;
    if (!ensure_read_buf(index))
        return false;
    for (uint32_t i = 0; i < index->origin_count; i++) {
        if (!index->dot_cap[i])
            continue;
        c->reach[i] = calloc(index->dot_cap[i], 1);
        if (!c->reach[i])
            return false;
    }
    for (uint32_t i = 0; i < index->entry_count; i++) {
        SfIndexSlot *slot = &index->slots[i];
        for (uint32_t h = 0; h < slot->head_count; h++) {
            SfHead *head = &slot->heads[h];
            if (head->kind == 4) {
                if (!mark_record_tree(c, head))
                    return false;
                continue;
            }
            if (!head->live || head->kind != 3)
                continue;
            const uint8_t *value = NULL;
            size_t value_len = 0;
            if (!read_head_record(index, slot, head, index->read_buf,
                                  SF_WAL_RECORD_MAX, &value, &value_len))
                return false;
            SfVersion ver;
            if (!decode_version(value, value_len, &ver) ||
                !mark_tree(c, &ver))
                return false;
        }
    }
    return true;
}

static void free_reachable(CompactCtx *c)
{
    for (uint32_t i = 0; i < SF_INDEX_ORIGINS_MAX; i++) {
        free(c->reach[i]);
        c->reach[i] = NULL;
    }
}

// A write still shows if its key's slot holds its stamp. Legacy deletes at
// the GC watermark stay so replay rebuilds it. A dead v3 commit stays until
// its stamp is at or below the horizon, unless reclaiming at a cut (then
// every node has it and it always goes). Chunk records are kept unless a
// reclaim proves the cut cannot reach them.
static bool compact_keep(void *ctx, unsigned version, const uint8_t *record,
                         size_t record_len, unsigned op, const SfStamp *stamp,
                         const uint8_t *key, size_t key_len)
{
    CompactCtx *c = ctx;
    SfIndex *index = c->index;
    if (op == SF_WAL_DELETE && stamp->lamport == index->gc_watermark)
        return true;
    if (version == 3) {
        if (op == SF_WAL_PUT && key_len == 1 && key[0] == 'c') {
            if (!c->reclaim)
                return true;
            int oi = origin_slot(index, stamp->origin);
            return oi >= 0 && stamp->oseq && stamp->oseq <= index->vv[oi] &&
                   stamp->oseq <= index->dot_cap[oi] && c->reach[oi] &&
                   c->reach[oi][stamp->oseq - 1];
        }
        const SfIndexSlot *slot = find_slot(index, key, key_len);
        bool keep = head_has_stamp(slot, stamp, 3);
        if (!keep && op == SF_WAL_PUT && key_len > 1 &&
            (key[0] == 'p' || key[0] == 'd')) {
            const uint8_t *value = NULL;
            size_t value_len = 0;
            SfVersion ver;
            if (sf_wal_parse_record(record, record_len, NULL, NULL, NULL,
                                    NULL, &value, &value_len) &&
                decode_version(value, value_len, &ver)) {
                for (uint8_t i = 0; i < ver.kill_count && !keep; i++) {
                    uint8_t kkey[SF_WAL_KEY_MAX];
                    size_t kkey_len = 0;
                    key_from_path(kkey, ver.kills[i].kind, ver.kills[i].path,
                                  ver.kills[i].path_len, &kkey_len);
                    keep = head_has_stamp(find_slot(index, kkey, kkey_len),
                                          stamp, 4);
                }
            }
        }
        if (keep)
            return true;
        if (c->reclaim)
            return false;
        return stamp->lamport > index->gc_horizon;
    }
    return head_has_stamp(find_slot(index, key, key_len), stamp, 2);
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

static bool record_crc_at(const SfIndex *index, uint64_t rec_off,
                          uint32_t *crc)
{
    if (!index->wal || index->wal->fd < 0)
        return false;
    uint8_t bytes[4];
    uint64_t at = rec_off + 24;
    size_t done = 0;
    while (done < sizeof bytes) {
        ssize_t n = pread(index->wal->fd, bytes + done, sizeof bytes - done,
                          (off_t)(at + done));
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return false;
        done += (size_t)n;
    }
    *crc = get_be32(bytes);
    return true;
}

static bool same_index(const SfIndex *a, const SfIndex *b)
{
    if (kept_slots(a) != kept_slots(b) || a->gc_watermark != b->gc_watermark ||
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
        if (!y || y->head_count != x->head_count ||
            y->has_v2_kill != x->has_v2_kill ||
            y->has_generation != x->has_generation ||
            (x->has_v2_kill &&
             (y->v2_kill.origin != x->v2_kill.origin ||
              y->v2_kill.oseq != x->v2_kill.oseq ||
              y->v2_kill.lamport != x->v2_kill.lamport)) ||
            (x->has_generation &&
             (y->generation.origin != x->generation.origin ||
              y->generation.oseq != x->generation.oseq ||
              y->generation.lamport != x->generation.lamport)))
            return false;
        for (uint32_t h = 0; h < x->head_count; h++) {
            const SfHead *xh = &x->heads[h], *yh = &y->heads[h];
            uint32_t crc_a = 0, crc_b = 0;
            if (xh->stamp.origin != yh->stamp.origin ||
                xh->stamp.oseq != yh->stamp.oseq ||
                xh->stamp.lamport != yh->stamp.lamport ||
                xh->kind != yh->kind || xh->live != yh->live ||
                xh->size != yh->size || xh->mtime != yh->mtime ||
                xh->val_len != yh->val_len || xh->rec_len != yh->rec_len ||
                !record_crc_at(a, xh->rec_off, &crc_a) ||
                !record_crc_at(b, yh->rec_off, &crc_b) || crc_a != crc_b)
                return false;
        }
    }
    return true;
}

static bool compact_impl(SfIndex *index, SfWal *wal, const char *path,
                         bool reclaim)
{
    static SfWal copy;
    static SfIndex check;
    CompactCtx ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.index = index;
    ctx.reclaim = reclaim;
    char tmp[4096];
    int n = path ? snprintf(tmp, sizeof tmp, "%s.compact", path) : -1;
    bool ok = index && wal && sf_index_session_count(index) == 0 &&
              n >= 0 && (size_t)n < sizeof tmp &&
              (unlink(tmp) < 0 && errno == ENOENT) &&
              (!reclaim || prepare_reachable(&ctx)) &&
              sf_wal_compact_to(wal, tmp, compact_keep, &ctx, &copy);
    if (ok && ctx.failed) {
        sf_wal_close(&copy);
        unlink(tmp);
        ok = false;
    }
    free_reachable(&ctx);
    if (!ok)
        return false;
    sf_index_init_mem(&check, index->mem_cap);
    if (!sf_index_load(&check, &copy) || !same_index(index, &check)) {
        if (copy.fd >= 0) {
            sf_wal_close(&copy);
            unlink(tmp);
        }
        sf_index_free(&check);
        return false;
    }
    if (!sf_wal_replace(wal, &copy, tmp, path)) {
        if (copy.fd >= 0) { // not renamed: the old log is still in use
            sf_wal_close(&copy);
            unlink(tmp);
            sf_index_free(&check);
            return false;
        }
        // Renamed but not made durable: the new log is in use and wal
        // refuses appends; its index is still the matching one.
        sf_index_free(index);
        *index = check;
        index->wal = wal;
        memset(&check, 0, sizeof check);
        return false;
    }
    sf_index_free(index);
    *index = check;
    index->wal = wal;
    memset(&check, 0, sizeof check);
    return true;
}

bool sf_index_compact(SfIndex *index, SfWal *wal, const char *path)
{
    return compact_impl(index, wal, path, false);
}

bool sf_index_reclaim(SfIndex *index, SfWal *wal, const char *path)
{
    return compact_impl(index, wal, path, true);
}

bool sf_index_load(SfIndex *index, SfWal *wal)
{
    if (!index || !wal)
        return false;
    uint64_t cap = index->magic == SF_INDEX_MAGIC ? index->mem_cap : 0;
    sf_index_init_mem(index, cap);
    index->wal = wal;
    if (!sf_wal_scan(wal, sf_index_apply, index)) {
        sf_index_free(index);
        return false;
    }
    return true;
}

// Mirrors sf_index_apply's checks so a record is never logged that replay would reject.
bool sf_index_can_apply(const SfIndex *index, unsigned op, const uint8_t *key,
                        size_t key_len, size_t value_len)
{
    (void)value_len;
    if (!index || (op != SF_WAL_PUT && op != SF_WAL_DELETE) ||
        (op == SF_WAL_DELETE && value_len) || !valid_key(key, key_len))
        return false;
    const SfIndexSlot *slot = find_slot((SfIndex *)index, key, key_len);
    uint64_t horizon = index->gc_candidate > index->gc_horizon
                           ? index->gc_candidate
                           : index->gc_horizon;
    bool add_head = slot == NULL || (key_len && key[0] == 'p' &&
                                     slot_find_v2_head(slot) < 0);
    if (slot == NULL && op == SF_WAL_PUT &&
        !room_for_key(index, key_len, horizon))
        return false;
    if ((slot == NULL || add_head) &&
        !can_fit_now_or_compacted(index, key, key_len, add_head, 0, 0))
        return false;
    return true;
}

static bool append_apply(SfIndex *index, SfWal *wal, const SfStamp *stamp,
                         unsigned op, const uint8_t *key, size_t key_len,
                         const uint8_t *value, size_t value_len,
                         uint64_t *seq_out)
{
    return append_apply_version(index, wal, stamp ? 2 : 1, stamp, op, key,
                                key_len, value, value_len, seq_out);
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
    bool tight = !index_mem_fits(index, index->entry_count + 1,
                                 index->key_used + (uint32_t)key_len);
    if (!tight || index->gc_candidate <= index->gc_horizon)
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
    if (!index || !wal || len < SF_WAL_HEADER ||
        !sf_wal_parse_record(record, len, &op, NULL, &key, &key_len, &value,
                             &value_len))
        return SF_INDEX_REMOTE_REJECTED;
    if (op == SF_WAL_IDENT || op == SF_WAL_HORIZON)
        return SF_INDEX_REMOTE_DUPLICATE; // per-node bookkeeping, not data
    unsigned version = record[4];
    SfStamp stamp;
    sf_wal_record_stamp(record, &stamp);
    int i = origin_slot(index, stamp.origin);
    uint64_t have = i < 0 ? 0 : index->vv[i];
    if (stamp.oseq <= have)
        return SF_INDEX_REMOTE_DUPLICATE;
    uint64_t last = 0;
    if (stamp.oseq != have + 1 || (index->self && stamp.origin == index->self) ||
        (i < 0 && stamp.lamport <= index->gc_watermark) ||
        (sf_index_retired(index, stamp.origin, &last) && stamp.oseq > last &&
         stamp.lamport <= index->gc_watermark) ||
        (op == SF_WAL_RETIRE && !retire_ok(index, value, value_len, i < 0)) ||
        (i < 0 && index->origin_count == SF_INDEX_ORIGINS_MAX) ||
        stamp.lamport == UINT64_MAX)
        return SF_INDEX_REMOTE_REJECTED;
    if (version == 3) {
        if (op == SF_WAL_NOOP) {
            if (key_len || value_len ||
                !log_horizon(index, wal, 0) ||
                !append_apply_version(index, wal, 3, &stamp, op, NULL, 0,
                                      NULL, 0, NULL))
                return SF_INDEX_REMOTE_REJECTED;
            return SF_INDEX_REMOTE_APPLIED;
        }
        if ((op != SF_WAL_PUT && op != SF_WAL_DELETE) || !key_len)
            return SF_INDEX_REMOTE_REJECTED;
        if (op == SF_WAL_PUT && key_len == 1 && key[0] == 'c') {
            if (value_len > SF_CHUNK_SIZE || (value_len && !value))
                return SF_INDEX_REMOTE_REJECTED;
            if (!log_horizon(index, wal, 0) ||
                !append_apply_version(index, wal, 3, &stamp, op, key, key_len,
                                      value, value_len, NULL))
                return SF_INDEX_REMOTE_REJECTED;
            return SF_INDEX_REMOTE_APPLIED;
        }
        bool dir_key = key[0] == 'd';
        if ((!dir_key && key[0] != 'p') ||
            (op == SF_WAL_DELETE && dir_key) || !valid_key(key, key_len))
            return SF_INDEX_REMOTE_REJECTED;
        if (op == SF_WAL_PUT) {
            SfVersion ver;
            if (!value || !decode_version(value, value_len, &ver) ||
                (dir_key ? ver.size || ver.depth
                         : !validate_version_tree(index, &ver)))
                return SF_INDEX_REMOTE_REJECTED;
            unsigned fmt = 0;
            if (ver.has_base && !dot_lookup(index, &ver.base, &fmt, NULL))
                return SF_INDEX_REMOTE_REJECTED;
            for (uint8_t i = 0; i < ver.kill_count; i++) {
                uint8_t kkey[SF_WAL_KEY_MAX];
                size_t kkey_len = 0;
                key_from_path(kkey, ver.kills[i].kind, ver.kills[i].path,
                              ver.kills[i].path_len, &kkey_len);
                if (!valid_key(kkey, kkey_len) ||
                    !dot_lookup(index, &ver.kills[i].base, &fmt, NULL))
                    return SF_INDEX_REMOTE_REJECTED;
            }
        } else {
            if (value_len != 0 && value_len != 20 && value_len != 40)
                return SF_INDEX_REMOTE_REJECTED;
            if (value_len >= 20) {
                SfStamp base = {get_be32(value), get_be64(value + 4),
                                get_be64(value + 12)};
                unsigned fmt = 0;
                if (!dot_lookup(index, &base, &fmt, NULL))
                    return SF_INDEX_REMOTE_REJECTED;
            }
        }
        if (!log_horizon(index, wal, key_len) ||
            !append_apply_version(index, wal, 3, &stamp, op, key, key_len,
                                  value, value_len, NULL))
            return SF_INDEX_REMOTE_REJECTED;
        return SF_INDEX_REMOTE_APPLIED;
    }
    if (op == SF_WAL_PUT || op == SF_WAL_DELETE) {
        const SfIndexSlot *slot = find_slot(index, key, key_len);
        if (slot && key[0] != 'p' && key_len &&
            !stamp_newer(stamp.lamport, stamp.origin, slot)) {
            op = SF_WAL_NOOP;
            key_len = value_len = 0;
        } else if (slot && key[0] == 'p' && key_len > 1) {
            bool killed = slot->has_v2_kill &&
                          stamp_le_lamport_origin(&stamp, &slot->v2_kill);
            int vi = slot_find_v2_head(slot);
            if (killed ||
                (vi >= 0 &&
                 !(stamp.lamport > slot->heads[vi].stamp.lamport ||
                   (stamp.lamport == slot->heads[vi].stamp.lamport &&
                    stamp.origin > slot->heads[vi].stamp.origin)))) {
                op = SF_WAL_NOOP;
                key_len = value_len = 0;
            }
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
        !append_apply_version(index, wal, 2, &stamp, op,
                              key_len ? key : NULL, key_len,
                              value_len ? value : NULL, value_len, NULL))
        return SF_INDEX_REMOTE_REJECTED;
    return SF_INDEX_REMOTE_APPLIED;
}

// shortcut: single-threaded callers only (semfsd loop, FUSE with -s).
static uint8_t joined[SF_WAL_VALUE_MAX];
static uint8_t copy_value_buf[SF_WAL_VALUE_MAX];

static bool commit_synced(SfIndex *index, SfWal *wal, unsigned op,
                          const uint8_t *key, size_t key_len,
                          const uint8_t *value, size_t len, uint64_t *seq_out)
{
    return sf_index_commit(index, wal, op, key, key_len, value, len,
                           seq_out) &&
           sf_wal_sync(wal);
}

static bool find_path_slot(SfIndex *index, const char *path,
                           SfIndexSlot **out)
{
    if (!index || !path)
        return false;
    size_t len = strlen(path);
    if (!valid_path((const uint8_t *)path, len) ||
        len + 1 > SF_WAL_KEY_MAX)
        return false;
    uint8_t key[SF_WAL_KEY_MAX];
    key[0] = 'p';
    memcpy(key + 1, path, len);
    SfIndexSlot *slot = find_slot(index, key, len + 1);
    if (out)
        *out = slot;
    return slot != NULL;
}


uint64_t sf_index_now_ms(void)
{
    return wb_monotonic_ns() / 1000000u;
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

static bool slot_conflict_oseq(const SfIndexSlot *slot)
{
    uint32_t main_idx = slot_main_index(slot);
    for (uint32_t i = 0; i < slot->head_count; i++) {
        if (i == main_idx || !slot->heads[i].live)
            continue;
        char ti[16];
        format_utc(slot->heads[i].mtime, ti);
        for (uint32_t j = i + 1; j < slot->head_count; j++) {
            if (j == main_idx || !slot->heads[j].live ||
                slot->heads[i].stamp.origin != slot->heads[j].stamp.origin)
                continue;
            char tj[16];
            format_utc(slot->heads[j].mtime, tj);
            if (!memcmp(ti, tj, sizeof ti))
                return true;
        }
    }
    return false;
}

// Builds one conflict basename. Long stems and extensions are truncated, and
// the parent directory's remaining path-room is respected.
static bool conflict_name_raw(const SfIndex *index, const SfIndexSlot *slot,
                              uint32_t head_idx, bool with_oseq, char *out,
                              size_t cap, bool *truncated)
{
    if (truncated)
        *truncated = false;
    const uint8_t *key = slot_key(index, slot);
    const char *path = (const char *)key + 1;
    size_t path_len = slot->key_len - 1;
    const char *base = path;
    size_t base_len = path_len, parent_len = 0;
    for (size_t i = path_len; i > 0; i--)
        if (path[i - 1] == '/') {
            base = path + i;
            base_len = path_len - i;
            parent_len = i == 1 ? 1 : i - 1;
            break;
        }
    if (!parent_len || !base_len)
        return false;
    size_t full_parent = parent_len + (parent_len == 1 ? 0 : 1);
    if (full_parent >= SF_WAL_KEY_MAX - 1)
        return false;
    size_t max_base = (SF_WAL_KEY_MAX - 1) - full_parent;
    size_t limit = cap ? cap - 1 : 0;
    if (limit > 255)
        limit = 255; // NAME_MAX
    if (limit > max_base)
        limit = max_base;
    if (!limit)
        return false;
    size_t stem_len = base_len;
    for (size_t i = base_len; i > 1; i--)
        if (base[i - 1] == '.') {
            stem_len = i - 1;
            break;
        }
    size_t ext_len = base_len - stem_len;
    const SfHead *h = &slot->heads[head_idx];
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
    if (sl < 0 || (size_t)sl >= sizeof suffix || (size_t)sl > limit)
        return false;
    size_t ext_keep = ext_len;
    if ((size_t)sl + ext_keep > limit)
        ext_keep = limit - (size_t)sl;
    size_t max_stem = limit - (size_t)sl - ext_keep;
    size_t keep = stem_len < max_stem ? stem_len : max_stem;
    if (truncated)
        *truncated = keep < stem_len || ext_keep < ext_len;
    size_t total = keep + (size_t)sl + ext_keep;
    memcpy(out, base, keep);
    memcpy(out + keep, suffix, (size_t)sl);
    memcpy(out + keep + sl, base + stem_len, ext_keep);
    out[total] = 0;
    return true;
}

typedef struct {
    SfIndex *index;
    uint8_t *flags;
    bool enabled, charged;
} SlotOseqCache;

static bool slot_oseq_cached(SlotOseqCache *cache, uint32_t index)
{
    if (!cache->enabled)
        return slot_conflict_oseq(&cache->index->slots[index]);
    if (!cache->flags) {
        size_t bytes = cache->index->entry_count;
        if (!bytes || !index_charge(cache->index, bytes)) {
            cache->enabled = false;
            return slot_conflict_oseq(&cache->index->slots[index]);
        }
        cache->flags = index_calloc(cache->index, bytes, 1);
        if (!cache->flags) {
            index_uncharge(cache->index, bytes);
            cache->enabled = false;
            return slot_conflict_oseq(&cache->index->slots[index]);
        }
        cache->charged = true;
    }
    if (!cache->flags[index])
        cache->flags[index] =
            slot_conflict_oseq(&cache->index->slots[index]) ? 2 : 1;
    return cache->flags[index] == 2;
}

static void slot_oseq_done(SlotOseqCache *cache)
{
    if (cache->charged && cache->index)
        index_uncharge(cache->index, cache->index->entry_count);
    free(cache->flags);
    cache->flags = NULL;
    cache->charged = false;
}

// Another truncated derived name in the same directory with the same base
// means both use the head dot so replicas agree on distinct names.
static bool conflict_name_collides(const SfIndex *index,
                                   const SfIndexSlot *slot, const char *name,
                                   size_t name_len, SlotOseqCache *cache)
{
    const char *path = (const char *)slot_key(index, slot) + 1;
    size_t path_len = slot->key_len - 1, parent_len = 0;
    for (size_t i = path_len; i > 0; i--)
        if (path[i - 1] == '/') {
            parent_len = i == 1 ? 1 : i - 1;
            break;
        }
    if (!parent_len)
        return false;
    char other[256];
    for (uint32_t i = 0; i < index->entry_count; i++) {
        const SfIndexSlot *s = &index->slots[i];
        if (s == slot || !s->live || s->key_len < 3)
            continue;
        const uint8_t *k = slot_key(index, s);
        if (k[0] != 'p')
            continue;
        const char *sp = (const char *)k + 1;
        size_t sp_len = s->key_len - 1, sp_parent = 0;
        for (size_t j = sp_len; j > 0; j--)
            if (sp[j - 1] == '/') {
                sp_parent = j == 1 ? 1 : j - 1;
                break;
            }
        if (sp_parent != parent_len || memcmp(sp, path, parent_len))
            continue;
        if (slot_oseq_cached(cache, i))
            continue;
        uint32_t main_idx = slot_main_index(s);
        for (uint32_t h = 0; h < s->head_count; h++) {
            if (h == main_idx || !s->heads[h].live)
                continue;
            if (!conflict_name_raw(index, s, h, false, other, sizeof other,
                                   NULL))
                continue;
            if (strlen(other) == name_len && !memcmp(other, name, name_len))
                return true;
        }
    }
    return false;
}

// Builds the derived conflict basename for one live extra head.
static bool conflict_basename(const SfIndex *index, const SfIndexSlot *slot,
                              uint32_t head_idx, bool slot_oseq, char *out,
                              size_t cap, SlotOseqCache *cache)
{
    if (head_idx >= slot->head_count || !slot->heads[head_idx].live)
        return false;
    if (head_idx == slot_main_index(slot))
        return false;
    bool truncated = false;
    if (!conflict_name_raw(index, slot, head_idx, slot_oseq, out, cap,
                           &truncated))
        return false;
    if (!slot_oseq && truncated &&
        conflict_name_collides(index, slot, out, strlen(out), cache))
        return conflict_name_raw(index, slot, head_idx, true, out, cap, NULL);
    return true;
}

// Real path (no derived names): file key, directory key or path prefix.
static bool raw_real_exists(const SfIndex *index, const char *path,
                            bool *is_dir)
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

// A path that is a derived conflict name (and not hidden by a real path)
// resolves to its slot and live head.
static bool resolve_conflict(SfIndex *index, const char *path,
                             SfIndexSlot **slot_out, uint32_t *head_idx_out)
{
    if (!index || !path)
        return false;
    size_t len = strlen(path);
    if (len < 2 || !valid_path((const uint8_t *)path, len) ||
        len + 1 > SF_WAL_KEY_MAX)
        return false;
    const char *slash = strrchr(path, '/');
    if (!slash || !slash[1])
        return false;
    size_t parent_len = slash == path ? 1 : (size_t)(slash - path);
    const char *base = slash + 1;
    size_t base_len = len - (size_t)(base - path);
    bool is_dir = false;
    if (raw_real_exists(index, path, &is_dir))
        return false; // a real path hides the derived one
    char name[256];
    SlotOseqCache cache = {index, NULL, true, false};
    bool found = false;
    for (uint32_t i = 0; i < index->entry_count && !found; i++) {
        SfIndexSlot *slot = &index->slots[i];
        if (!slot->live || slot->key_len < 3)
            continue;
        const uint8_t *key = slot_key(index, slot);
        if (key[0] != 'p')
            continue;
        const char *spath = (const char *)key + 1;
        size_t spath_len = slot->key_len - 1;
        const char *ss = NULL;
        for (size_t k = spath_len; k > 0; k--)
            if (spath[k - 1] == '/') {
                ss = spath + k - 1;
                break;
            }
        if (!ss)
            continue;
        size_t sparent_len = ss == spath ? 1 : (size_t)(ss - spath);
        if (sparent_len != parent_len ||
            memcmp(spath, path, parent_len))
            continue;
        bool oseq = slot_oseq_cached(&cache, i);
        for (uint32_t h = 0; h < slot->head_count; h++) {
            if (!conflict_basename(index, slot, h, oseq, name, sizeof name,
                                   &cache))
                continue;
            if (strlen(name) == base_len && !memcmp(name, base, base_len)) {
                if (slot_out)
                    *slot_out = slot;
                if (head_idx_out)
                    *head_idx_out = h;
                found = true;
                break;
            }
        }
    }
    slot_oseq_done(&cache);
    return found;
}

// Writes the derived full path of a head into out when it fits.
static bool conflict_full_path(const SfIndex *index, const SfIndexSlot *slot,
                               uint32_t head_idx, bool slot_oseq, char *out,
                               size_t cap, SlotOseqCache *cache)
{
    char base[256];
    if (!conflict_basename(index, slot, head_idx, slot_oseq, base,
                           sizeof base, cache))
        return false;
    const char *path = (const char *)slot_key(index, slot) + 1;
    size_t path_len = slot->key_len - 1;
    const char *slash = NULL;
    for (size_t k = path_len; k > 0; k--)
        if (path[k - 1] == '/') {
            slash = path + k - 1;
            break;
        }
    if (!slash)
        return false;
    size_t parent_len = slash == path ? 1 : (size_t)(slash - path);
    size_t blen = strlen(base);
    if (parent_len + (parent_len == 1 ? 0 : 1) + blen + 1 > cap)
        return false;
    memcpy(out, path, parent_len);
    size_t pos = parent_len;
    if (parent_len != 1)
        out[pos++] = '/';
    memcpy(out + pos, base, blen + 1);
    return true;
}

static void reserve_origin_undo(SfIndex *index, ApplyReserve *r)
{
    if (r->new_origin < 0)
        return;
    int oi = r->new_origin;
    r->new_origin = -1;
    if (index->origin_count != (uint32_t)oi + 1 || index->vv[oi] != 0)
        return;
    if (index->dots[oi]) {
        uint64_t bytes = (uint64_t)index->dot_cap[oi] * sizeof(uint64_t);
        free(index->dots[oi]);
        index->dots[oi] = NULL;
        index->dot_cap[oi] = 0;
        index_uncharge(index, bytes);
    }
    index->origin_count--;
}

static void apply_reserve_free_heads(ApplyReserve *r)
{
    if (r->heads) {
        free(r->heads);
        r->heads = NULL;
    }
    for (unsigned i = 0; i < SF_RENAME_KILLS_MAX; i++) {
        free(r->kill_heads[i]);
        r->kill_heads[i] = NULL;
    }
}

static void apply_reserve_undo(SfIndex *index, ApplyReserve *r)
{
    apply_reserve_free_heads(r);
    reserve_origin_undo(index, r);
}

// Everything apply_internal needs to allocate is reserved here, before the
// record is written to the WAL.
static bool apply_reserve(SfIndex *index, unsigned version,
                          const SfStamp *stamp, unsigned op,
                          const uint8_t *key, size_t key_len,
                          const uint8_t *value, size_t value_len,
                          ApplyReserve *r)
{
    memset(r, 0, sizeof *r);
    r->new_origin = -1;
    if (!index || !stamp)
        return false;
    if (op == SF_WAL_IDENT) {
        if (!stamp->origin || (index->self && index->self != stamp->origin))
            return false;
        return true;
    }
    if (op == SF_WAL_HORIZON)
        return true;
    if (op != SF_WAL_PUT && op != SF_WAL_DELETE && op != SF_WAL_NOOP &&
        op != SF_WAL_RETIRE)
        return false;
    bool new_origin = origin_slot(index, stamp->origin) < 0;
    if (op == SF_WAL_RETIRE &&
        !retire_ok(index, value, value_len, new_origin))
        return false;
    if (new_origin &&
        (index->origin_count >= SF_INDEX_ORIGINS_MAX || stamp->oseq != 1))
        return false;
    int oi = new_origin ? ensure_origin(index, stamp->origin)
                        : origin_slot(index, stamp->origin);
    if (oi < 0 || stamp->oseq != index->vv[oi] + 1)
        return false;
    if (new_origin)
        r->new_origin = oi;
    if (!dot_reserve(index, oi, stamp->oseq)) {
        reserve_origin_undo(index, r);
        return false;
    }
    if (op == SF_WAL_RETIRE || op == SF_WAL_NOOP)
        return true;
    SfVersion ver;
    memset(&ver, 0, sizeof ver);
    if (version == 3) {
        if (!key || !key_len) {
            apply_reserve_undo(index, r);
            return false;
        }
        if (op == SF_WAL_PUT && key_len == 1 && key[0] == 'c') {
            if (value_len > SF_CHUNK_SIZE || (value_len && !value)) {
                apply_reserve_undo(index, r);
                return false;
            }
            return true;
        }
        bool dir_key = key[0] == 'd';
        if ((!dir_key && key[0] != 'p') ||
            (op == SF_WAL_DELETE && dir_key) || !valid_key(key, key_len)) {
            apply_reserve_undo(index, r);
            return false;
        }
        unsigned fmt = 0;
        if (op == SF_WAL_PUT) {
            if (!value || !decode_version(value, value_len, &ver) ||
                (dir_key ? ver.size || ver.depth
                         : !validate_version_tree(index, &ver)) ||
                (ver.has_base &&
                 !dot_lookup(index, &ver.base, &fmt, NULL))) {
                apply_reserve_undo(index, r);
                return false;
            }
            for (uint8_t i = 0; i < ver.kill_count; i++)
                if (!dot_lookup(index, &ver.kills[i].base, &fmt, NULL)) {
                    apply_reserve_undo(index, r);
                    return false;
                }
        } else if (value_len == 40 && value) {
            SfStamp base = {get_be32(value), get_be64(value + 4),
                            get_be64(value + 12)};
            if (!dot_lookup(index, &base, &fmt, NULL)) {
                apply_reserve_undo(index, r);
                return false;
            }
        } else if (value_len == 20 && value) {
            SfStamp base = {get_be32(value), get_be64(value + 4),
                            get_be64(value + 12)};
            if (!dot_lookup(index, &base, &fmt, NULL)) {
                apply_reserve_undo(index, r);
                return false;
            }
        } else if (value_len != 0) {
            apply_reserve_undo(index, r);
            return false;
        }
    } else if ((value_len && !value) || !valid_key(key, key_len)) {
        apply_reserve_undo(index, r);
        return false;
    }
    uint64_t reserved_heads = 0;
    if (version == 3 && op == SF_WAL_PUT) {
        for (uint8_t i = 0; i < ver.kill_count; i++) {
            uint8_t kkey[SF_WAL_KEY_MAX];
            size_t kkey_len = 0;
            key_from_path(kkey, ver.kills[i].kind, ver.kills[i].path,
                          ver.kills[i].path_len, &kkey_len);
            SfIndexSlot *kslot = find_slot(index, kkey, kkey_len);
            if (!kslot) {
                if (!index_mem_fits(index, index->entry_count + 1,
                                    index->key_used + (uint32_t)kkey_len))
                    compact_slots(index);
                if (!index_reserve(index, index->entry_count + 1,
                                   index->key_used + (uint32_t)kkey_len)) {
                    apply_reserve_undo(index, r);
                    return false;
                }
                uint64_t delta = (uint64_t)2 * sizeof(SfHead);
                if (index->mem_used + reserved_heads + delta > index->mem_cap ||
                    !(r->kill_heads[i] = index_alloc(index, (size_t)delta))) {
                    apply_reserve_undo(index, r);
                    return false;
                }
                reserved_heads += delta;
            } else if (ver.kills[i].kind != 'd' &&
                       !heads_reserve(index, kslot, kslot->head_count + 1)) {
                apply_reserve_undo(index, r);
                return false;
            }
        }
    }
    bool live = op == SF_WAL_PUT;
    SfIndexSlot *slot = find_slot(index, key, key_len);
    if (!slot) {
        if (version != 3 && !live && stamp->lamport <= index->gc_horizon)
            return true;
        if (!index_mem_fits(index, index->entry_count + 1,
                            index->key_used + (uint32_t)key_len))
            compact_slots(index);
        if (!index_reserve(index, index->entry_count + 1,
                           index->key_used + (uint32_t)key_len)) {
            apply_reserve_undo(index, r);
            return false;
        }
        uint64_t delta = (uint64_t)2 * sizeof(SfHead);
        if (index->mem_used + reserved_heads + delta > index->mem_cap ||
            !(r->heads = index_alloc(index, (size_t)delta))) {
            apply_reserve_undo(index, r);
            return false;
        }
    } else if (version == 3) {
        if (key[0] != 'd' &&
            !heads_reserve(index, slot, slot->head_count + 1)) {
            apply_reserve_undo(index, r);
            return false;
        }
    } else if (key[0] != 'p') {
        return true;
    } else if (!(slot->has_v2_kill &&
                 stamp_le_lamport_origin(stamp, &slot->v2_kill)) &&
               slot_find_v2_head(slot) < 0 &&
               !heads_reserve(index, slot, slot->head_count + 1)) {
        apply_reserve_undo(index, r);
        return false;
    }
    return true;
}

static uint64_t sessions_pages_mem(const SfIndex *index)
{
    uint64_t total = 0;
    if (!index->sessions)
        return 0;
    for (unsigned i = 0; i < SF_SESSIONS; i++) {
        const SfSession *s = &index->sessions[i];
        total += (uint64_t)s->page_cap * sizeof(SfDirtyPage *) +
                 (uint64_t)s->hash_cap * sizeof(uint32_t) +
                 (uint64_t)s->page_count * sizeof(SfDirtyPage);
    }
    return total;
}

static bool append_apply_version(SfIndex *index, SfWal *wal,
                                 unsigned version, const SfStamp *stamp,
                                 unsigned op, const uint8_t *key,
                                 size_t key_len, const uint8_t *value,
                                 size_t value_len, uint64_t *seq_out)
{
    ApplyReserve res;
    if (!apply_reserve(index, version, stamp, op, key, key_len, value,
                       value_len, &res))
        return false;
    uint64_t seq = 0, rec_off = wal->valid_end;
    if (!sf_wal_append_version(wal, version, stamp, op, key, key_len, value,
                               value_len, &seq)) {
        apply_reserve_undo(index, &res);
        return false;
    }
    uint32_t rec_len = (uint32_t)((version == 1 ? SF_WAL_HEADER
                                                : SF_WAL_HEADER_V2) +
                                  key_len + value_len);
    if (!apply_internal(index, op, seq, version, stamp, key, key_len, value,
                        value_len, rec_off, rec_len, &res)) {
        apply_reserve_free_heads(&res);
        SfSession *saved = index->sessions;
        uint64_t candidate = index->gc_candidate;
        int fail_at = index->alloc_fail_at;
        index->sessions = NULL;
        bool loaded = sf_wal_truncate(wal, seq) &&
                      sf_index_load(index, wal);
        if (!loaded)
            wal->next_seq = UINT64_MAX;
        index->sessions = saved;
        if (loaded) {
            index->mem_used += sessions_pages_mem(index);
            index->gc_candidate = candidate;
            index->alloc_fail_at = fail_at;
        }
        return false;
    }
    apply_reserve_free_heads(&res);
    if (seq_out)
        *seq_out = seq;
    return true;
}

static bool prepare_local_stamp_nh(SfIndex *index, SfWal *wal,
                                   SfStamp *stamp)
{
    if (!index || !wal || index->frozen ||
        sf_index_retired(index, index->self, NULL) ||
        ((!index->self || origin_slot(index, index->self) < 0) &&
         index->origin_count == SF_INDEX_ORIGINS_MAX))
        return false;
    if (!sf_index_ensure_self(index, wal) || index->lamport == UINT64_MAX)
        return false;
    stamp->origin = index->self;
    stamp->oseq = sf_index_vv(index, index->self) + 1;
    stamp->lamport = index->lamport + 1;
    return true;
}

static bool prepare_local_stamp(SfIndex *index, SfWal *wal, size_t key_len,
                                SfStamp *stamp)
{
    if (!index || !wal || index->frozen ||
        sf_index_retired(index, index->self, NULL) ||
        ((!index->self || origin_slot(index, index->self) < 0) &&
         index->origin_count == SF_INDEX_ORIGINS_MAX))
        return false;
    if (!sf_index_ensure_self(index, wal) || index->lamport == UINT64_MAX ||
        !log_horizon(index, wal, key_len) || index->lamport == UINT64_MAX)
        return false;
    stamp->origin = index->self;
    stamp->oseq = sf_index_vv(index, index->self) + 1;
    stamp->lamport = index->lamport + 1;
    return true;
}

static bool dot_can_fit(const SfIndex *index, uint32_t origin, uint64_t oseq)
{
    int oi = origin_slot(index, origin);
    uint32_t cap = oi >= 0 ? index->dot_cap[oi] : 0;
    uint32_t ncap = cap;
    while (ncap < oseq) {
        if (ncap > UINT32_MAX / 2)
            return false;
        ncap = ncap ? ncap * 2 : 8;
    }
    uint64_t delta = (uint64_t)(ncap - cap) * sizeof(uint64_t);
    return index->mem_used + delta <= index->mem_cap;
}

// Appends one v3 chunk record (data chunk or page); no flush. Returns its dot.
static bool append_chunk_record(SfIndex *index, SfWal *wal,
                                const uint8_t *data, size_t len, SfId *id_out)
{
    if (!index || !wal || len > SF_CHUNK_SIZE || (len && !data))
        return false;
    SfStamp stamp;
    if (!prepare_local_stamp_nh(index, wal, &stamp) ||
        !dot_can_fit(index, stamp.origin, stamp.oseq))
        return false;
    if (!append_apply_version(index, wal, 3, &stamp, SF_WAL_PUT,
                              (const uint8_t *)"c", 1, data, len, NULL))
        return false;
    if (id_out) {
        id_out->origin = stamp.origin;
        id_out->oseq = stamp.oseq;
    }
    return true;
}

static SfIndexSlot *find_kind_slot(SfIndex *index, uint8_t kind,
                                   const uint8_t *path, size_t path_len)
{
    if (!index || !path || !path_len || path_len + 1 > SF_WAL_KEY_MAX)
        return NULL;
    uint8_t key[SF_WAL_KEY_MAX];
    size_t key_len = 0;
    key_from_path(key, kind, path, path_len, &key_len);
    return find_slot(index, key, key_len);
}

static bool path_key_kind(uint8_t kind, const char *path, uint8_t *key,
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

static bool effective_legacy_kill(SfIndex *index, uint8_t kind,
                                  const char *path, bool has_base,
                                  const SfStamp *base, SfStamp *legacy)
{
    SfIndexSlot *slot =
        find_kind_slot(index, kind, (const uint8_t *)path, strlen(path));
    bool has_legacy = false;
    if (slot && slot->has_v2_kill) {
        *legacy = slot->v2_kill;
        has_legacy = true;
    }
    if (has_base) {
        unsigned fmt = 0;
        if (dot_lookup(index, base, &fmt, NULL) && fmt == 2 &&
            (!has_legacy || !stamp_le_lamport_origin(base, legacy))) {
            *legacy = *base;
            has_legacy = true;
        }
    }
    return has_legacy;
}

static bool path_is_new_object(SfIndex *index, uint8_t kind, const char *path,
                               bool has_base, const SfStamp *base)
{
    if (!has_base)
        return true;
    SfIndexSlot *slot =
        find_kind_slot(index, kind, (const uint8_t *)path, strlen(path));
    if (!slot || !slot->live)
        return true;
    int hi = slot_find_head(slot, base);
    return hi < 0 || !slot->heads[hi].live;
}

// Writes a v3 version header (base, effective legacy kill, optional rename
// kills) into value; returns its length or 0 on failure.
static size_t version_head_write(SfIndex *index, uint8_t kind, const char *path,
                                 uint64_t size, uint64_t mtime, bool has_base,
                                 const SfStamp *base, uint8_t depth,
                                 bool force_new, const SfVersionKill *kills,
                                 uint8_t kill_count, uint8_t *value)
{
    if (!index || !value || kill_count > SF_RENAME_KILLS_MAX)
        return 0;
    SfStamp legacy = {0, 0, 0}, generation = {0, 0, 0};
    bool has_legacy =
        effective_legacy_kill(index, kind, path, has_base, base, &legacy);
    bool is_new = force_new ||
                  path_is_new_object(index, kind, path, has_base, base);
    SfIndexSlot *cur =
        find_kind_slot(index, kind, (const uint8_t *)path, strlen(path));
    bool has_generation = !is_new && cur && cur->has_generation;
    if (has_generation)
        generation = cur->generation;
    unsigned flags = 0;
    if (has_base)
        flags |= SF_VERSION_FLAG_BASE;
    if (has_legacy)
        flags |= SF_VERSION_FLAG_LEGACY;
    if (kill_count)
        flags |= SF_VERSION_FLAG_RENAME;
    if (is_new)
        flags |= SF_VERSION_FLAG_NEW;
    if (has_generation)
        flags |= SF_VERSION_FLAG_GENERATION;
    size_t at = SF_VERSION_HEAD;
    put_be64(value, size);
    put_be64(value + 8, mtime);
    value[16] = (uint8_t)flags;
    value[17] = depth;
    if (has_base) {
        put_be32(value + at, base->origin);
        put_be64(value + at + 4, base->oseq);
        put_be64(value + at + 12, base->lamport);
        at += SF_VERSION_BASE;
    }
    if (has_legacy) {
        put_be32(value + at, legacy.origin);
        put_be64(value + at + 4, legacy.oseq);
        put_be64(value + at + 12, legacy.lamport);
        at += SF_VERSION_LEGACY;
    }
    if (has_generation) {
        put_be32(value + at, generation.origin);
        put_be64(value + at + 4, generation.oseq);
        put_be64(value + at + 12, generation.lamport);
        at += SF_VERSION_GENERATION;
    }
    if (kill_count) {
        value[at++] = kill_count;
        for (uint8_t i = 0; i < kill_count; i++) {
            if (!valid_path(kills[i].path, kills[i].path_len) ||
                kills[i].path_len + 1 > SF_WAL_KEY_MAX ||
                at + SF_RENAME_KILL_FIXED + kills[i].path_len > SF_WAL_VALUE_MAX)
                return 0;
            value[at++] = kills[i].kind;
            value[at++] = (uint8_t)(kills[i].path_len >> 8);
            value[at++] = (uint8_t)kills[i].path_len;
            memcpy(value + at, kills[i].path, kills[i].path_len);
            at += kills[i].path_len;
            put_be32(value + at, kills[i].base.origin);
            put_be64(value + at + 4, kills[i].base.oseq);
            put_be64(value + at + 12, kills[i].base.lamport);
            at += SF_VERSION_BASE;
        }
    }
    return at;
}

static bool commit_value_at(SfIndex *index, SfWal *wal, uint8_t kind,
                            const char *path, const uint8_t *value,
                            size_t value_len, uint64_t *seq_out)
{
    if (!index || !wal || !path || (!value && value_len) || !value_len)
        return false;
    uint8_t key[SF_WAL_KEY_MAX];
    size_t key_len = 0;
    if (!path_key_kind(kind, path, key, &key_len))
        return false;
    if (!can_fit_now_or_compacted(index, key, key_len, true, 0, 0))
        return false;
    SfStamp stamp;
    if (!prepare_local_stamp(index, wal, key_len, &stamp))
        return false;
    return append_apply_version(index, wal, 3, &stamp, SF_WAL_PUT, key,
                                key_len, value, value_len, seq_out);
}

static bool commit_file_value(SfIndex *index, SfWal *wal, const char *path,
                              const uint8_t *value, size_t value_len,
                              uint64_t *seq_out)
{
    return commit_value_at(index, wal, 'p', path, value, value_len, seq_out);
}

// One v3 commit record holding the whole file inline (depth 0). No flush;
// the caller flushes once the record and anything before it is in the WAL.
static bool commit_file_inline(SfIndex *index, SfWal *wal, const char *path,
                               const uint8_t *content, size_t size,
                               bool has_base, const SfStamp *base,
                               uint64_t mtime, uint64_t *seq_out)
{
    if (!index || !wal || !path || (!content && size) ||
        size > SF_INLINE_MAX)
        return false;
    static uint8_t value[SF_WAL_VALUE_MAX];
    size_t hdr = version_head_write(index, 'p', path, size, mtime, has_base,
                                    base, 0, false, NULL, 0, value);
    if (!hdr || hdr + size > SF_WAL_VALUE_MAX)
        return false;
    if (size)
        memcpy(value + hdr, content, size);
    return commit_file_value(index, wal, path, value, hdr + size, seq_out);
}

static bool commit_file_delete(SfIndex *index, SfWal *wal, const char *path,
                               bool has_base, const SfStamp *base,
                               uint64_t *seq_out)
{
    uint8_t key[SF_WAL_KEY_MAX];
    size_t key_len = 0;
    size_t path_len = strlen(path);
    if (!index || !wal || !path || path_len < 2 ||
        !path_key_kind('p', path, key, &key_len))
        return false;
    uint8_t value[40];
    size_t value_len = 0;
    SfStamp legacy = {0, 0, 0};
    bool has_legacy =
        has_base && effective_legacy_kill(index, 'p', path, has_base, base,
                                          &legacy);
    if (has_base) {
        put_be32(value, base->origin);
        put_be64(value + 4, base->oseq);
        put_be64(value + 12, base->lamport);
        value_len = 20;
    }
    if (has_legacy) {
        put_be32(value + 20, legacy.origin);
        put_be64(value + 24, legacy.oseq);
        put_be64(value + 32, legacy.lamport);
        value_len = 40;
    }
    if (!can_fit_now_or_compacted(index, key, key_len, true, 0, 0))
        return false;
    SfStamp stamp;
    if (!prepare_local_stamp(index, wal, key_len, &stamp))
        return false;
    return append_apply_version(index, wal, 3, &stamp, SF_WAL_DELETE, key,
                                key_len, value_len ? value : NULL, value_len,
                                seq_out);
}

static void rename_kill_set(SfVersionKill *kill, uint8_t kind, const char *path,
                            size_t path_len, const SfStamp *base)
{
    kill->kind = kind;
    kill->path = (const uint8_t *)path;
    kill->path_len = path_len;
    kill->base = *base;
}

static bool build_file_copy_value(SfIndex *index, SfWal *wal,
                                  const char *path,
                                  const SfIndexSlot *src_slot,
                                  const SfHead *src, bool has_base,
                                  const SfStamp *base,
                                  const SfVersionKill *kills,
                                  uint8_t kill_count, uint8_t *value,
                                  size_t *value_len)
{
    *value_len = 0;
    if (src->kind == 2) {
        const uint8_t *content = NULL;
        size_t clen = 0;
        if (!load_head(index, src_slot, src, &content, &clen))
            return false;
        if (clen <= SF_INLINE_MAX) {
            size_t hdr = version_head_write(
                index, 'p', path, clen, (uint64_t)time(NULL), has_base, base,
                0, true, kills, kill_count, value);
            if (!hdr || hdr + clen > SF_WAL_VALUE_MAX)
                return false;
            if (clen)
                memcpy(value + hdr, content, clen);
            *value_len = hdr + clen;
            return true;
        }
        if (clen > SF_CHUNK_SIZE)
            return false;
        SfId id;
        if (!append_chunk_record(index, wal, content, clen, &id))
            return false;
        size_t hdr = version_head_write(
            index, 'p', path, clen, (uint64_t)time(NULL), has_base, base, 1,
            true, kills, kill_count, value);
        if (!hdr || hdr + 12 > SF_WAL_VALUE_MAX)
            return false;
        id_encode(value + hdr, id);
        *value_len = hdr + 12;
        return true;
    }
    if (src->kind != 3)
        return false;
    const uint8_t *val = NULL;
    size_t val_len = 0;
    if (!read_head_record(index, src_slot, src, version_buf,
                          sizeof version_buf, &val, &val_len))
        return false;
    SfVersion ver;
    if (!decode_version(val, val_len, &ver) || ver.size != src->size)
        return false;
    size_t hdr = version_head_write(
        index, 'p', path, ver.size, (uint64_t)time(NULL), has_base, base,
        ver.depth, true, kills, kill_count, value);
    if (!hdr || hdr + ver.payload_len > SF_WAL_VALUE_MAX)
        return false;
    memcpy(value + hdr, ver.payload, ver.payload_len);
    *value_len = hdr + ver.payload_len;
    return true;
}

static void session_free_pages(SfIndex *index, SfSession *s)
{
    uint64_t bytes = (uint64_t)s->page_cap * sizeof(SfDirtyPage *) +
                     (uint64_t)s->hash_cap * sizeof(uint32_t) +
                     (uint64_t)s->page_count * sizeof(SfDirtyPage);
    for (uint32_t i = 0; i < s->page_count; i++)
        free(s->pages[i]);
    free(s->pages);
    free(s->page_hash);
    index_uncharge(index, bytes);
    s->pages = NULL;
    s->page_hash = NULL;
    s->page_count = s->page_cap = s->hash_cap = 0;
}

static void session_free_storage(SfIndex *index, SfSession *s)
{
    free(s->buf);
    free(s->top);
    session_free_pages(index, s);
    s->buf = NULL;
    s->top = NULL;
    s->large = false;
    s->depth = 0;
    s->buf_chunk = UINT64_MAX;
    s->buf_len = 0;
    s->buf_dirty = false;
}

static SfSession *session_find(SfIndex *index, const char *path)
{
    if (!index || !index->sessions || !path)
        return NULL;
    for (unsigned i = 0; i < SF_SESSIONS; i++)
        if (index->sessions[i].used &&
            !strcmp(index->sessions[i].path, path))
            return &index->sessions[i];
    return NULL;
}

static uint32_t page_hash_key(uint8_t level, uint32_t index)
{
    uint64_t k = ((uint64_t)level << 32) | index;
    k ^= k >> 33;
    k *= UINT64_C(0xff51afd7ed558ccd);
    k ^= k >> 33;
    return (uint32_t)k;
}

static SfDirtyPage *session_dirty_find(const SfSession *s, uint8_t level,
                                       uint32_t index)
{
    if (!s->hash_cap || !s->page_hash)
        return NULL;
    uint32_t i = page_hash_key(level, index) % s->hash_cap;
    while (s->page_hash[i]) {
        SfDirtyPage *p = s->pages[s->page_hash[i] - 1];
        if (p->level == level && p->index == index)
            return p;
        i = i + 1 == s->hash_cap ? 0 : i + 1;
    }
    return NULL;
}

// A changed page id makes this page's appended record stale, and every
// ancestor that would need the new id.
static void session_invalidate_appended(SfSession *s, uint8_t level,
                                        uint32_t index)
{
    for (uint8_t l = level; l < s->depth; l++) {
        SfDirtyPage *p = session_dirty_find(s, l, index);
        if (p)
            p->appended = false;
        index >>= 10;
    }
}

static bool session_dirty_rehash(SfIndex *index, SfSession *s, uint32_t cap)
{
#if SIZE_MAX <= UINT32_MAX
    if ((uint64_t)cap > SIZE_MAX / sizeof(uint32_t))
        return false;
#endif
    uint64_t old_bytes = (uint64_t)s->hash_cap * sizeof(uint32_t);
    uint64_t new_bytes = (uint64_t)cap * sizeof(uint32_t);
    if (!index_charge(index, new_bytes - old_bytes))
        return false;
    uint32_t *grown = index_calloc(index, cap, sizeof *grown);
    if (!grown) {
        index_uncharge(index, new_bytes - old_bytes);
        return false;
    }
    for (uint32_t i = 0; i < s->page_count; i++) {
        SfDirtyPage *p = s->pages[i];
        uint32_t h = page_hash_key(p->level, p->index) % cap;
        while (grown[h])
            h = h + 1 == cap ? 0 : h + 1;
        grown[h] = i + 1;
    }
    free(s->page_hash);
    s->page_hash = grown;
    s->hash_cap = cap;
    return true;
}

static SfDirtyPage *session_dirty_create(SfIndex *index, SfSession *s,
                                         uint8_t level, uint32_t page_index)
{
    if (s->page_count == s->page_cap) {
        uint32_t cap = s->page_cap ? s->page_cap * 2 : 8;
#if SIZE_MAX <= UINT32_MAX
        if ((uint64_t)cap > SIZE_MAX / sizeof(SfDirtyPage *))
            return NULL;
#endif
        uint64_t old_bytes = (uint64_t)s->page_cap * sizeof(SfDirtyPage *);
        uint64_t new_bytes = (uint64_t)cap * sizeof(SfDirtyPage *);
        if (!index_charge(index, new_bytes - old_bytes))
            return NULL;
        SfDirtyPage **grown = index_realloc(index, s->pages, (size_t)new_bytes);
        if (!grown) {
            index_uncharge(index, new_bytes - old_bytes);
            return NULL;
        }
        s->pages = grown;
        s->page_cap = cap;
    }
    if (!s->hash_cap || (s->page_count + 1) * 2 > s->hash_cap) {
        uint32_t cap = s->hash_cap ? s->hash_cap * 2 : 16;
        if (!session_dirty_rehash(index, s, cap))
            return NULL;
    }
    if (!index_charge(index, sizeof(SfDirtyPage)))
        return NULL;
    SfDirtyPage *p = index_calloc(index, 1, sizeof *p);
    if (!p) {
        index_uncharge(index, sizeof(SfDirtyPage));
        return NULL;
    }
    p->level = level;
    p->index = page_index;
    s->pages[s->page_count] = p;
    uint32_t h = page_hash_key(level, page_index) % s->hash_cap;
    while (s->page_hash[h])
        h = h + 1 == s->hash_cap ? 0 : h + 1;
    s->page_hash[h] = s->page_count + 1;
    s->page_count++;
    return p;
}

static bool session_get_page_ids(SfIndex *index, SfSession *s, uint8_t level,
                                 uint32_t page_index, SfId *ids)
{
    SfDirtyPage *p = session_dirty_find(s, level, page_index);
    if (p) {
        memcpy(ids, p->ids, sizeof p->ids);
        return true;
    }
    SfId pid = {0, 0};
    if (level == s->depth - 1) {
        if (s->top && page_index < SF_PAGE_IDS)
            pid = s->top[page_index];
    } else {
        SfId parent[SF_PAGE_IDS];
        if (!session_get_page_ids(index, s, (uint8_t)(level + 1),
                                  page_index >> 10, parent))
            return false;
        pid = parent[page_index % SF_PAGE_IDS];
    }
    if (id_hole(pid)) {
        memset(ids, 0, SF_PAGE_IDS * sizeof *ids);
        return true;
    }
    return read_page_ids(index, pid, ids);
}

static SfDirtyPage *session_ensure_page(SfIndex *index, SfSession *s,
                                        uint8_t level, uint32_t page_index)
{
    SfDirtyPage *p = session_dirty_find(s, level, page_index);
    if (p)
        return p;
    SfId ids[SF_PAGE_IDS];
    if (!session_get_page_ids(index, s, level, page_index, ids))
        return NULL;
    p = session_dirty_create(index, s, level, page_index);
    if (!p)
        return NULL;
    memcpy(p->ids, ids, sizeof p->ids);
    return p;
}

static bool session_chunk_id(SfIndex *index, SfSession *s, uint64_t ci,
                             SfId *id)
{
    id->origin = id->oseq = 0;
    if (s->depth == 1) {
        if (s->top && ci < SF_PAGE_IDS)
            *id = s->top[ci];
        return true;
    }
    SfId ids[SF_PAGE_IDS];
    if (!session_get_page_ids(index, s, 1, (uint32_t)(ci >> 10), ids))
        return false;
    *id = ids[ci % SF_PAGE_IDS];
    return true;
}

static bool session_set_chunk_id(SfIndex *index, SfSession *s, uint64_t ci,
                                 SfId id)
{
    if (s->depth == 1) {
        if (!s->top || ci >= SF_PAGE_IDS)
            return false;
        s->top[ci] = id;
        return true;
    }
    uint32_t page_index = (uint32_t)(ci >> 10);
    SfDirtyPage *p = session_ensure_page(index, s, 1, page_index);
    if (!p)
        return false;
    p->ids[ci % SF_PAGE_IDS] = id;
    session_invalidate_appended(s, 1, page_index);
    return true;
}

static bool session_alloc_top(SfIndex *index, SfSession *s)
{
    if (!s->top) {
        s->top = index_calloc(index, SF_PAGE_IDS, sizeof *s->top);
        if (!s->top)
            return false;
    }
    return true;
}

static bool session_grow_depth(SfIndex *index, SfSession *s, uint8_t depth)
{
    if (depth > SF_DEPTH_MAX)
        return false;
    if (!session_alloc_top(index, s))
        return false;
    while (s->depth < depth) {
        uint8_t old = s->depth;
        if (!old)
            return false;
        SfDirtyPage *p = session_dirty_create(index, s, old, 0);
        if (!p)
            return false;
        memcpy(p->ids, s->top, sizeof p->ids);
        memset(s->top, 0, SF_PAGE_IDS * sizeof *s->top);
        s->depth++;
        (void)index;
    }
    return true;
}

static bool session_switch_large(SfIndex *index, SfSession *s,
                                 uint64_t new_size)
{
    if (s->large)
        return true;
    uint8_t depth = file_depth(new_size);
    if (!depth || depth > SF_DEPTH_MAX || !session_alloc_top(index, s))
        return false;
    memset(s->top, 0, SF_PAGE_IDS * sizeof *s->top);
    s->depth = depth;
    s->large = true;
    s->buf_chunk = 0;
    uint64_t old = s->size;
    if (old > SF_CHUNK_SIZE)
        old = SF_CHUNK_SIZE;
    s->buf_len = (uint32_t)old;
    if (s->buf && old < SF_SESSION_BUF)
        memset(s->buf + old, 0, SF_SESSION_BUF - old);
    s->buf_dirty = true;
    s->size = new_size;
    s->dirty = true;
    return true;
}

// Flushes the one chunk buffer as a chunk record and updates the tree.
static bool flush_chunk_buffer(SfIndex *index, SfWal *wal, SfSession *s)
{
    if (!s->large || !s->buf_dirty)
        return true;
    uint64_t ci = s->buf_chunk;
    uint64_t start = ci * SF_CHUNK_SIZE;
    if (start >= s->size) {
        s->buf_dirty = false;
        s->buf_chunk = UINT64_MAX;
        s->buf_len = 0;
        return true;
    }
    uint64_t allowed = s->size - start;
    if (allowed > SF_CHUNK_SIZE)
        allowed = SF_CHUNK_SIZE;
    size_t len = s->buf_len < allowed ? s->buf_len : (size_t)allowed;
    SfId id = {0, 0};
    if (len && !append_chunk_record(index, wal, s->buf, len, &id))
        return false;
    if (!session_set_chunk_id(index, s, ci, id))
        return false;
    if (len < SF_CHUNK_SIZE)
        memset(s->buf + len, 0, SF_CHUNK_SIZE - len);
    s->buf_dirty = false;
    s->buf_chunk = UINT64_MAX;
    s->buf_len = 0;
    return true;
}

static int session_read_slice(SfIndex *index, SfSession *s, uint64_t offset,
                              void *buf, size_t len, size_t *got)
{
    if (got)
        *got = 0;
    if (offset >= s->size || !len)
        return SF_INDEX_READ_OK;
    uint64_t remaining = s->size - offset;
    size_t want = len < remaining ? len : (size_t)remaining;
    uint8_t *out = buf;
    if (!s->large) {
        memmove(out, s->buf + offset, want);
        if (got)
            *got = want;
        return SF_INDEX_READ_OK;
    }
    size_t done = 0;
    while (done < want) {
        uint64_t pos = offset + done;
        uint64_t ci = pos / SF_CHUNK_SIZE;
        size_t in_chunk = (size_t)(pos % SF_CHUNK_SIZE);
        size_t take = SF_CHUNK_SIZE - in_chunk;
        if (take > want - done)
            take = want - done;
        if (s->buf_dirty && s->buf_chunk == ci) {
            for (size_t i = 0; i < take; i++) {
                size_t at = in_chunk + i;
                out[done + i] = at < s->buf_len ? s->buf[at] : 0;
            }
        } else {
            SfId id;
            if (!session_chunk_id(index, s, ci, &id))
                return SF_INDEX_READ_IO;
            if (id_hole(id)) {
                memset(out + done, 0, take);
            } else {
                const uint8_t *cv = NULL;
                size_t cvl = 0;
                if (!read_dot_chunk(index, id, &cv, &cvl))
                    return SF_INDEX_READ_IO;
                for (size_t i = 0; i < take; i++) {
                    size_t at = in_chunk + i;
                    out[done + i] = at < cvl ? cv[at] : 0;
                }
            }
        }
        done += take;
    }
    if (got)
        *got = done;
    return SF_INDEX_READ_OK;
}

static void session_prune_pages(SfIndex *index, SfSession *s, uint64_t chunks)
{
    uint32_t kept = 0;
    for (uint32_t i = 0; i < s->page_count; i++) {
        SfDirtyPage *p = s->pages[i];
        uint64_t per = UINT64_C(1) << (10 * p->level);
        uint64_t needed = chunks ? (chunks + per - 1) / per : 0;
        if (p->index < needed)
            s->pages[kept++] = p;
        else {
            free(p);
            index_uncharge(index, sizeof(SfDirtyPage));
        }
    }
    s->page_count = kept;
    if (s->hash_cap && s->page_hash) {
        memset(s->page_hash, 0, (size_t)s->hash_cap * sizeof *s->page_hash);
        for (uint32_t i = 0; i < kept; i++) {
            SfDirtyPage *p = s->pages[i];
            uint32_t h = page_hash_key(p->level, p->index) % s->hash_cap;
            while (s->page_hash[h])
                h = h + 1 == s->hash_cap ? 0 : h + 1;
            s->page_hash[h] = i + 1;
        }
    }
}

static bool session_clear_beyond(SfIndex *index, SfSession *s,
                                 uint64_t new_size)
{
    uint64_t chunks = (new_size + SF_CHUNK_SIZE - 1) / SF_CHUNK_SIZE;
    if (s->depth == 1) {
        if (s->top)
            for (uint32_t i = (uint32_t)chunks; i < SF_PAGE_IDS; i++)
                s->top[i] = (SfId){0, 0};
        return true;
    }
    SfDirtyPage *boundary[SF_DEPTH_MAX + 1];
    uint32_t keep[SF_DEPTH_MAX + 1];
    memset(boundary, 0, sizeof boundary);
    memset(keep, 0, sizeof keep);
    // Materialize boundary pages first: an allocation failure then leaves
    // every page copy, and no cleared id.
    if (chunks > 0) {
        uint64_t last_leaf = (chunks - 1) >> 10;
        uint32_t leaf_keep = (uint32_t)(chunks - (last_leaf << 10));
        if (leaf_keep < SF_PAGE_IDS) {
            boundary[1] = session_ensure_page(index, s, 1,
                                              (uint32_t)last_leaf);
            if (!boundary[1])
                return false;
            keep[1] = leaf_keep;
        }
    }
    for (uint8_t level = 2; level < s->depth; level++) {
        if (!chunks)
            break;
        uint64_t per = UINT64_C(1) << (10 * level);
        uint64_t child = per >> 10;
        uint64_t last_page = (chunks - 1) / per;
        uint64_t rem = chunks - last_page * per;
        uint32_t child_keep = (uint32_t)((rem + child - 1) / child);
        if (child_keep < SF_PAGE_IDS) {
            boundary[level] = session_ensure_page(index, s, level,
                                                  (uint32_t)last_page);
            if (!boundary[level])
                return false;
            keep[level] = child_keep;
        }
    }
    session_prune_pages(index, s, chunks);
    for (uint8_t level = 1; level < s->depth; level++) {
        SfDirtyPage *p = boundary[level];
        if (!p)
            continue;
        for (uint32_t j = keep[level]; j < SF_PAGE_IDS; j++)
            p->ids[j] = (SfId){0, 0};
        session_invalidate_appended(s, level, p->index);
    }
    uint64_t per_top = UINT64_C(1) << (10 * (s->depth - 1));
    uint64_t top_count = chunks ? (chunks + per_top - 1) / per_top : 0;
    if (s->top)
        for (uint32_t i = (uint32_t)top_count; i < SF_PAGE_IDS; i++)
            s->top[i] = (SfId){0, 0};
    return true;
}

static bool session_lower_depth(SfIndex *index, SfWal *wal, SfSession *s,
                                 uint8_t final_depth)
{
    (void)wal;
    if (final_depth == 0 || final_depth >= s->depth)
        return true;
    if (final_depth == 1) {
        uint64_t chunks = (s->size + SF_CHUNK_SIZE - 1) / SF_CHUNK_SIZE;
        if (chunks > SF_PAGE_IDS || !s->top)
            return false;
        SfId *ntop = index_calloc(index, SF_PAGE_IDS, sizeof *ntop);
        if (!ntop)
            return false;
        for (uint64_t i = 0; i < chunks; i++) {
            if (!session_chunk_id(index, s, i, &ntop[i])) {
                free(ntop);
                return false;
            }
        }
        free(s->top);
        s->top = ntop;
        session_free_pages(index, s);
        s->depth = 1;
        return true;
    }
    // depth 3 -> 2: top becomes the level-1 page ids.
    uint64_t chunks = (s->size + SF_CHUNK_SIZE - 1) / SF_CHUNK_SIZE;
    uint64_t pages = (chunks + SF_PAGE_IDS - 1) / SF_PAGE_IDS;
    if (pages > SF_PAGE_IDS || !s->top)
        return false;
    SfId *ntop = index_calloc(index, SF_PAGE_IDS, sizeof *ntop);
    if (!ntop)
        return false;
    for (uint64_t p = 0; p < pages; p++) {
        SfDirtyPage *dp = session_dirty_find(s, 1, (uint32_t)p);
        if (dp && !dp->appended) {
            static uint8_t raw[SF_PAGE_IDS * 12];
            for (unsigned i = 0; i < SF_PAGE_IDS; i++)
                id_encode(raw + i * 12, dp->ids[i]);
            if (!append_chunk_record(index, wal, raw, sizeof raw, &ntop[p])) {
                free(ntop);
                return false;
            }
        } else if (dp) {
            // Already appended during a previous attempt: find its id from
            // the current tree's parent.
            SfId parent[SF_PAGE_IDS];
            if (!session_get_page_ids(index, s, 2, (uint32_t)(p >> 10),
                                      parent)) {
                free(ntop);
                return false;
            }
            ntop[p] = parent[p % SF_PAGE_IDS];
        } else {
            SfId parent[SF_PAGE_IDS];
            if (!session_get_page_ids(index, s, 2, (uint32_t)(p >> 10),
                                      parent)) {
                free(ntop);
                return false;
            }
            ntop[p] = parent[p % SF_PAGE_IDS];
        }
    }
    free(s->top);
    s->top = ntop;
    session_free_pages(index, s);
    s->depth = 2;
    return true;
}

// The commit record is in the WAL and applied; only its durability is left.
static bool session_finish_commit(SfIndex *index, SfWal *wal, SfSession *s,
                                  uint64_t seq, uint64_t *seq_out)
{
    s->pending_sync = true;
    s->pending_seq = seq;
    if (!sf_wal_sync(wal))
        return false;
    if (seq_out)
        *seq_out = seq;
    session_free_storage(index, s);
    memset(s, 0, sizeof *s);
    return true;
}

static bool session_commit_one(SfIndex *index, SfWal *wal, SfSession *s,
                               uint64_t *seq_out)
{
    if (!s || !s->used)
        return true;
    if (s->pending_sync) {
        if (!sf_wal_sync(wal))
            return false;
        if (seq_out)
            *seq_out = s->pending_seq;
        session_free_storage(index, s);
        memset(s, 0, sizeof *s);
        return true;
    }
    if (!s->large) {
        uint64_t seq = 0;
        if (!commit_file_inline(index, wal, s->path, s->buf, (size_t)s->size,
                                s->has_base, &s->base, (uint64_t)time(NULL),
                                &seq))
            return false;
        return session_finish_commit(index, wal, s, seq, seq_out);
    }
    if (s->size <= SF_INLINE_MAX) {
        if (!flush_chunk_buffer(index, wal, s))
            return false;
        size_t got = 0;
        if (session_read_slice(index, s, 0, s->buf, (size_t)s->size, &got) !=
                SF_INDEX_READ_OK ||
            got != s->size)
            return false;
        bool has_base = s->has_base;
        SfStamp base = s->base;
        uint64_t seq = 0;
        if (!commit_file_inline(index, wal, s->path, s->buf, (size_t)s->size,
                                has_base, &base, (uint64_t)time(NULL), &seq))
            return false;
        return session_finish_commit(index, wal, s, seq, seq_out);
    }
    if (!flush_chunk_buffer(index, wal, s))
        return false;
    uint8_t fd = file_depth(s->size);
    if (!fd || fd > SF_DEPTH_MAX)
        return false;
    if (fd > s->depth && !session_grow_depth(index, s, fd))
        return false;
    if (fd < s->depth && !session_lower_depth(index, wal, s, fd))
        return false;
    if (fd >= 2) {
        uint64_t chunks = (s->size + SF_CHUNK_SIZE - 1) / SF_CHUNK_SIZE;
        for (uint8_t level = 1; level < fd; level++) {
            uint64_t chunks_per_page = UINT64_C(1) << (10 * level);
            uint64_t needed_pages = (chunks + chunks_per_page - 1) /
                                    chunks_per_page;
            for (uint32_t pi = 0; pi < s->page_count; pi++) {
                SfDirtyPage *p = s->pages[pi];
                if (p->level != level || p->appended ||
                    p->index >= needed_pages)
                    continue;
                SfDirtyPage *par = NULL;
                if (level == fd - 1) {
                    if (p->index >= SF_PAGE_IDS || !s->top)
                        return false;
                } else {
                    par = session_ensure_page(
                        index, s, (uint8_t)(level + 1), p->index >> 10);
                    if (!par)
                        return false;
                }
                static uint8_t raw[SF_PAGE_IDS * 12];
                for (unsigned i = 0; i < SF_PAGE_IDS; i++)
                    id_encode(raw + i * 12, p->ids[i]);
                SfId id;
                if (!append_chunk_record(index, wal, raw, sizeof raw, &id))
                    return false;
                if (level == fd - 1)
                    s->top[p->index] = id;
                else {
                    session_invalidate_appended(s, (uint8_t)(level + 1),
                                                p->index >> 10);
                    par->ids[p->index % SF_PAGE_IDS] = id;
                }
                p->appended = true;
            }
        }
    }
    uint64_t cap_top = UINT64_C(1) << (16 + 10 * (fd - 1));
    uint64_t top_count = (s->size + cap_top - 1) / cap_top;
    size_t payload = (size_t)(top_count * 12);
    if (top_count > SF_PAGE_IDS || !s->top)
        return false;
    static uint8_t value[SF_WAL_VALUE_MAX];
    size_t hdr = version_head_write(index, 'p', s->path, s->size,
                                    (uint64_t)time(NULL), s->has_base,
                                    &s->base, fd, false, NULL, 0, value);
    if (!hdr || hdr + payload > SF_WAL_VALUE_MAX)
        return false;
    for (uint64_t i = 0; i < top_count; i++)
        id_encode(value + hdr + i * 12, s->top[i]);
    uint64_t seq = 0;
    if (!commit_file_value(index, wal, s->path, value, hdr + payload, &seq))
        return false;
    return session_finish_commit(index, wal, s, seq, seq_out);
}

static SfSession *session_open(SfIndex *index, SfWal *wal, const char *path)
{
    SfSession *existing = session_find(index, path);
    if (existing)
        return existing;
    if (!index->sessions) {
        index->sessions = calloc(SF_SESSIONS, sizeof *index->sessions);
        if (!index->sessions)
            return NULL;
    }
    SfSession *slot = NULL;
    for (unsigned i = 0; i < SF_SESSIONS && !slot; i++)
        if (!index->sessions[i].used)
            slot = &index->sessions[i];
    if (!slot) {
        for (unsigned i = 0; i < SF_SESSIONS; i++) {
            SfSession *ss = &index->sessions[i];
            if (!slot || ss->lru < slot->lru)
                slot = ss;
        }
        if (!session_commit_one(index, wal, slot, NULL))
            return NULL;
    }
    SfIndexSlot *key_slot = NULL;
    bool exists = find_path_slot(index, path, &key_slot);
    SfHead *base_head = NULL;
    if (exists && key_slot->head_count)
        base_head = &key_slot->heads[slot_main_index(key_slot)];
    uint8_t *buf = malloc(SF_SESSION_BUF);
    if (!buf)
        return NULL;
    memset(buf, 0, SF_SESSION_BUF);
    memset(slot, 0, sizeof *slot);
    slot->buf = buf;
    slot->buf_chunk = UINT64_MAX;
    slot->used = true;
    slot->dirty = true;
    snprintf(slot->path, sizeof slot->path, "%s", path);
    if (exists && key_slot->head_count) {
        slot->has_base = true;
        slot->base = base_head->stamp;
    }
    if (base_head && base_head->live && base_head->size > 0) {
        uint64_t size = base_head->size;
        if (size > SF_FILE_MAX) {
            session_free_storage(index, slot);
            memset(slot, 0, sizeof *slot);
            return NULL;
        }
        if (base_head->kind == 3) {
            const uint8_t *val = NULL;
            size_t val_len = 0;
            if (!read_head_record(index, key_slot, base_head, version_buf,
                                  sizeof version_buf, &val, &val_len)) {
                session_free_storage(index, slot);
                memset(slot, 0, sizeof *slot);
                return NULL;
            }
            SfVersion ver;
            if (!decode_version(val, val_len, &ver) || ver.size != size) {
                session_free_storage(index, slot);
                memset(slot, 0, sizeof *slot);
                return NULL;
            }
            if (ver.depth == 0) {
                if (ver.payload_len > SF_SESSION_BUF) {
                    session_free_storage(index, slot);
                    memset(slot, 0, sizeof *slot);
                    return NULL;
                }
                memcpy(slot->buf, ver.payload, ver.payload_len);
                slot->size = size;
            } else {
                if (!session_alloc_top(index, slot)) {
                    session_free_storage(index, slot);
                    memset(slot, 0, sizeof *slot);
                    return NULL;
                }
                memset(slot->top, 0, SF_PAGE_IDS * sizeof *slot->top);
                uint64_t top_count = ver.payload_len / 12;
                if (top_count > SF_PAGE_IDS) {
                    session_free_storage(index, slot);
                    memset(slot, 0, sizeof *slot);
                    return NULL;
                }
                for (uint64_t i = 0; i < top_count; i++)
                    slot->top[i] = id_decode(ver.payload + i * 12);
                slot->large = true;
                slot->depth = ver.depth;
                slot->size = size;
            }
        } else {
            const uint8_t *content = NULL;
            size_t clen = 0;
            if (!load_head(index, key_slot, base_head, &content, &clen) ||
                clen > SF_SESSION_BUF) {
                session_free_storage(index, slot);
                memset(slot, 0, sizeof *slot);
                return NULL;
            }
            memcpy(slot->buf, content, clen);
            slot->size = size;
            if (size > SF_INLINE_MAX) {
                // Legacy v2 value larger than the v3 inline limit: keep it as
                // chunk 0 in a depth-1 tree.
                if (!session_alloc_top(index, slot)) {
                    session_free_storage(index, slot);
                    memset(slot, 0, sizeof *slot);
                    return NULL;
                }
                memset(slot->top, 0, SF_PAGE_IDS * sizeof *slot->top);
                slot->large = true;
                slot->depth = 1;
                slot->buf_chunk = 0;
                slot->buf_len = (uint32_t)clen;
                slot->buf_dirty = true;
            }
        }
    }
    slot->lru = ++index->session_clock;
    slot->last_used_ms = sf_index_now_ms();
    return slot;
}

// Writing to a conflict name first renames that head to a real file of the
// same name, then the write proceeds on the real path. No flush yet: the
// session commit flushes this rename together with the write.
static bool materialize_conflict(SfIndex *index, SfWal *wal, const char *path)
{
    SfIndexSlot *cslot = NULL;
    uint32_t hidx = 0;
    if (!resolve_conflict(index, path, &cslot, &hidx))
        return true;
    const SfHead head = cslot->heads[hidx];
    char source_orig[SF_WAL_KEY_MAX];
    size_t olen = cslot->key_len - 1;
    memcpy(source_orig, slot_key(index, cslot) + 1, olen);
    source_orig[olen] = 0;
    SfIndexSlot *tslot = NULL;
    bool has_base = false;
    SfStamp base = {0, 0, 0};
    if (find_path_slot(index, path, &tslot) && tslot->head_count) {
        base = tslot->heads[slot_main_index(tslot)].stamp;
        has_base = true;
    }
    SfVersionKill kills[1];
    rename_kill_set(&kills[0], 'p', source_orig, olen, &head.stamp);
    size_t value_len = 0;
    if (!build_file_copy_value(index, wal, path, cslot, &head, has_base,
                               has_base ? &base : NULL, kills, 1,
                               copy_value_buf, &value_len))
        return false;
    return commit_value_at(index, wal, 'p', path, copy_value_buf, value_len,
                           NULL);
}

bool sf_index_stage_write(SfIndex *index, SfWal *wal, const char *path,
                          uint64_t offset, const void *data, size_t len)
{
    if (!index || !wal || !path || (len && !data) ||
        offset > SF_FILE_MAX || len > SF_FILE_MAX - offset)
        return false;
    size_t path_len = strlen(path);
    if (!valid_path((const uint8_t *)path, path_len) ||
        path_len + 1 > SF_WAL_KEY_MAX)
        return false;
    if (index->frozen || sf_index_retired(index, index->self, NULL))
        return false;
    if (!len) {
        bool is_dir = false;
        if (session_find(index, path) ||
            sf_index_exists(index, path, &is_dir))
            return true;
        SfSession *s = session_open(index, wal, path);
        if (!s)
            return false;
        s->dirty = true;
        s->lru = ++index->session_clock;
        s->last_used_ms = sf_index_now_ms();
        return true;
    }
    if (!materialize_conflict(index, wal, path))
        return false;
    bool fresh = session_find(index, path) == NULL;
    SfSession *s = session_open(index, wal, path);
    if (!s)
        return false;
    if (s->pending_sync) {
        if (!session_commit_one(index, wal, s, NULL)) {
            if (fresh)
                (void)discard_new_session(index, path, false);
            return false;
        }
        s = session_open(index, wal, path);
        if (!s)
            return false;
        fresh = true;
    }
    uint64_t end = offset + len;
    if (end < s->size)
        end = s->size;
    if (!s->large && end <= SF_INLINE_MAX) {
        if (offset > s->size)
            memset(s->buf + s->size, 0, (size_t)(offset - s->size));
        memcpy(s->buf + offset, data, len);
        if (end > s->size)
            s->size = end;
        s->dirty = true;
        s->lru = ++index->session_clock;
        s->last_used_ms = sf_index_now_ms();
        return true;
    }
    uint64_t old_size = s->size;
    bool old_dirty = s->dirty;
    uint64_t old_lru = s->lru, old_last = s->last_used_ms;
    if (!s->large && !session_switch_large(index, s, end)) {
        if (fresh)
            (void)discard_new_session(index, path, false);
        return false;
    }
    uint64_t first = offset / SF_CHUNK_SIZE;
    uint64_t last = (offset + len - 1) / SF_CHUNK_SIZE;
    if (first == last && s->buf_dirty && s->buf_chunk == first) {
        uint8_t nd = file_depth(end);
        if (nd > s->depth && !session_grow_depth(index, s, nd)) {
            if (fresh)
                (void)discard_new_session(index, path, false);
            return false;
        }
        uint64_t chunk_start = first * SF_CHUNK_SIZE;
        uint64_t local = offset - chunk_start;
        if (local + len > s->buf_len)
            s->buf_len = (uint32_t)(local + len);
        memcpy(s->buf + local, data, len);
        if (end > s->size)
            s->size = end;
        s->buf_dirty = true;
        s->dirty = true;
        s->lru = ++index->session_clock;
        s->last_used_ms = sf_index_now_ms();
        return true;
    }
    // Flush the one buffered chunk first: it keeps the old bytes in the
    // tree, so rollback only has to restore ids.
    if (!flush_chunk_buffer(index, wal, s)) {
        s->size = old_size;
        s->dirty = old_dirty;
        s->lru = old_lru;
        s->last_used_ms = old_last;
        if (fresh)
            (void)discard_new_session(index, path, false);
        return false;
    }
    SfId *old_ids = NULL;
    if (last - first + 1 > SIZE_MAX / sizeof(SfId)) {
        s->size = old_size;
        s->dirty = old_dirty;
        s->lru = old_lru;
        s->last_used_ms = old_last;
        if (fresh)
            (void)discard_new_session(index, path, false);
        return false;
    }
    size_t nchunks = (size_t)(last - first + 1);
    uint64_t old_bytes = (uint64_t)nchunks * sizeof *old_ids;
    if (!index_charge(index, old_bytes)) {
        s->size = old_size;
        s->dirty = old_dirty;
        s->lru = old_lru;
        s->last_used_ms = old_last;
        if (fresh)
            (void)discard_new_session(index, path, false);
        return false;
    }
    old_ids = index_alloc(index, nchunks * sizeof *old_ids);
    if (!old_ids) {
        index_uncharge(index, old_bytes);
        s->size = old_size;
        s->dirty = old_dirty;
        s->lru = old_lru;
        s->last_used_ms = old_last;
        if (fresh)
            (void)discard_new_session(index, path, false);
        return false;
    }
    for (size_t i = 0; i < nchunks; i++) {
        if (!session_chunk_id(index, s, first + i, &old_ids[i])) {
            free(old_ids);
            index_uncharge(index, old_bytes);
            s->size = old_size;
            s->dirty = old_dirty;
            s->lru = old_lru;
            s->last_used_ms = old_last;
            if (fresh)
                (void)discard_new_session(index, path, false);
            return false;
        }
    }
    if (end > s->size)
        s->size = end;
    size_t flushed = 0;
    uint8_t nd = file_depth(s->size);
    if (nd > s->depth && !session_grow_depth(index, s, nd))
        goto rollback;
    size_t at = 0;
    for (uint64_t ci = first; ci <= last; ci++) {
        if (s->buf_dirty && s->buf_chunk != ci) {
            if (!flush_chunk_buffer(index, wal, s))
                goto rollback;
            flushed++;
        }
        if (!s->buf_dirty || s->buf_chunk != ci) {
            memset(s->buf, 0, SF_CHUNK_SIZE);
            SfId id;
            if (!session_chunk_id(index, s, ci, &id))
                goto rollback;
            s->buf_chunk = ci;
            s->buf_len = 0;
            s->buf_dirty = false;
            if (!id_hole(id)) {
                const uint8_t *cv = NULL;
                size_t cvl = 0;
                if (!read_dot_chunk(index, id, &cv, &cvl) ||
                    cvl > SF_CHUNK_SIZE)
                    goto rollback;
                memcpy(s->buf, cv, cvl);
                s->buf_len = (uint32_t)cvl;
            }
        }
        uint64_t chunk_start = ci * SF_CHUNK_SIZE;
        uint64_t local = (offset > chunk_start ? offset : chunk_start) -
                         chunk_start;
        uint64_t part = end - (chunk_start + local);
        if (part > SF_CHUNK_SIZE - local)
            part = SF_CHUNK_SIZE - local;
        if (part > len - at)
            part = len - at;
        if (local + part > s->buf_len)
            s->buf_len = (uint32_t)(local + part);
        memcpy(s->buf + local, (const uint8_t *)data + at, (size_t)part);
        s->buf_dirty = true;
        at += (size_t)part;
    }
    s->dirty = true;
    s->lru = ++index->session_clock;
    s->last_used_ms = sf_index_now_ms();
    free(old_ids);
    index_uncharge(index, old_bytes);
    return true;
rollback:
    for (size_t i = 0; i < flushed; i++)
        (void)session_set_chunk_id(index, s, first + i, old_ids[i]);
    s->buf_dirty = false;
    s->buf_chunk = UINT64_MAX;
    s->buf_len = 0;
    s->size = old_size;
    s->dirty = old_dirty;
    s->lru = old_lru;
    s->last_used_ms = old_last;
    free(old_ids);
    index_uncharge(index, old_bytes);
    if (fresh)
        (void)discard_new_session(index, path, false);
    return false;
}

static bool session_large_to_small(SfIndex *index, SfWal *wal, SfSession *s,
                                   uint64_t new_size)
{
    if (!s->large)
        return true;
    if (!flush_chunk_buffer(index, wal, s))
        return false;
    if (new_size > SF_SESSION_BUF)
        return false;
    size_t got = 0;
    if (session_read_slice(index, s, 0, s->buf, (size_t)new_size, &got) !=
            SF_INDEX_READ_OK ||
        got != new_size)
        return false;
    if (new_size < SF_SESSION_BUF)
        memset(s->buf + new_size, 0, (size_t)(SF_SESSION_BUF - new_size));
    free(s->top);
    s->top = NULL;
    session_free_pages(index, s);
    s->large = false;
    s->depth = 0;
    s->buf_chunk = UINT64_MAX;
    s->buf_len = 0;
    s->buf_dirty = false;
    s->size = new_size;
    s->dirty = true;
    return true;
}

bool sf_index_stage_truncate(SfIndex *index, SfWal *wal, const char *path,
                             uint64_t size)
{
    if (!index || !wal || !path || size > SF_FILE_MAX)
        return false;
    size_t path_len = strlen(path);
    if (!valid_path((const uint8_t *)path, path_len) ||
        path_len + 1 > SF_WAL_KEY_MAX)
        return false;
    if (index->frozen || sf_index_retired(index, index->self, NULL))
        return false;
    if (!materialize_conflict(index, wal, path))
        return false;
    SfSession *s = session_find(index, path);
    bool fresh = s == NULL;
    if (!s) {
        SfIndexSlot *slot = NULL;
        if (!find_path_slot(index, path, &slot) || !slot->live ||
            !slot->head_count)
            return false;
        s = session_open(index, wal, path);
        if (!s)
            return false;
    }
    if (s->pending_sync) {
        if (!session_commit_one(index, wal, s, NULL)) {
            if (fresh)
                (void)discard_new_session(index, path, false);
            return false;
        }
        s = session_open(index, wal, path);
        if (!s)
            return false;
        fresh = true;
    }
    if (!s->large && size <= SF_INLINE_MAX) {
        if (size > s->size)
            memset(s->buf + s->size, 0, (size_t)(size - s->size));
        else if (size < s->size)
            memset(s->buf + size, 0, (size_t)(s->size - size));
        s->size = size;
        s->dirty = true;
        s->lru = ++index->session_clock;
        s->last_used_ms = sf_index_now_ms();
        return true;
    }
    if (!s->large) {
        if (!session_switch_large(index, s, size)) {
            if (fresh)
                (void)discard_new_session(index, path, false);
            return false;
        }
        s->lru = ++index->session_clock;
        s->last_used_ms = sf_index_now_ms();
        return true;
    }
    if (size <= SF_INLINE_MAX) {
        if (!session_large_to_small(index, wal, s, size)) {
            if (fresh)
                (void)discard_new_session(index, path, false);
            return false;
        }
        s->lru = ++index->session_clock;
        s->last_used_ms = sf_index_now_ms();
        return true;
    }
    uint64_t old_size = s->size;
    if (size > old_size) {
        uint8_t nd = file_depth(size);
        if (nd > s->depth && !session_grow_depth(index, s, nd)) {
            if (fresh)
                (void)discard_new_session(index, path, false);
            return false;
        }
        s->size = size;
        s->dirty = true;
        s->lru = ++index->session_clock;
        s->last_used_ms = sf_index_now_ms();
        return true;
    }
    if (size == old_size) {
        s->dirty = true;
        return true;
    }
    // Shrink inside the large representation. Flush and read the trimmed
    // chunk before clearing anything, so a failure changes nothing visible.
    if (!flush_chunk_buffer(index, wal, s)) {
        if (fresh)
            (void)discard_new_session(index, path, false);
        return false;
    }
    bool trim = false;
    uint64_t last = 0;
    uint32_t allowed = 0;
    if (size % SF_CHUNK_SIZE != 0) {
        last = size / SF_CHUNK_SIZE;
        allowed = (uint32_t)(size - last * SF_CHUNK_SIZE);
        SfId id;
        if (!session_chunk_id(index, s, last, &id)) {
            if (fresh)
                (void)discard_new_session(index, path, false);
            return false;
        }
        if (!id_hole(id)) {
            const uint8_t *cv = NULL;
            size_t cvl = 0;
            if (!read_dot_chunk(index, id, &cv, &cvl)) {
                if (fresh)
                    (void)discard_new_session(index, path, false);
                return false;
            }
            if (cvl > allowed) {
                memset(s->buf, 0, SF_CHUNK_SIZE);
                memcpy(s->buf, cv, (size_t)allowed);
                trim = true;
            }
        }
    }
    if (!session_clear_beyond(index, s, size)) {
        if (fresh)
            (void)discard_new_session(index, path, false);
        return false;
    }
    if (trim) {
        s->buf_chunk = last;
        s->buf_len = allowed;
        s->buf_dirty = true;
    }
    s->size = size;
    s->dirty = true;
    s->lru = ++index->session_clock;
    s->last_used_ms = sf_index_now_ms();
    return true;
}

bool sf_index_session_commit(SfIndex *index, SfWal *wal, const char *path)
{
    if (!index || !wal || !path)
        return false;
    return session_commit_one(index, wal, session_find(index, path), NULL);
}

bool sf_index_session_dirty(const SfIndex *index, const char *path)
{
    SfSession *s = session_find((SfIndex *)index, path);
    return s && s->used && s->dirty;
}

bool sf_index_sessions_active(const SfIndex *index)
{
    if (!index || !index->sessions)
        return false;
    for (unsigned i = 0; i < SF_SESSIONS; i++)
        if (index->sessions[i].used && index->sessions[i].dirty)
            return true;
    return false;
}

bool sf_index_sessions_commit_all(SfIndex *index, SfWal *wal)
{
    if (!index || !wal)
        return false;
    bool ok = true;
    if (index->sessions)
        for (unsigned i = 0; i < SF_SESSIONS; i++)
            if (index->sessions[i].used &&
                !session_commit_one(index, wal, &index->sessions[i], NULL))
                ok = false;
    return ok;
}

bool sf_index_sessions_tick(SfIndex *index, SfWal *wal, uint64_t now_ms)
{
    if (!index || !wal)
        return false;
    bool ok = true;
    if (index->sessions)
        for (unsigned i = 0; i < SF_SESSIONS; i++) {
            SfSession *s = &index->sessions[i];
            if (!s->used || !s->dirty ||
                now_ms < s->last_used_ms ||
                now_ms - s->last_used_ms < SF_SESSION_IDLE_MS)
                continue;
            if (!session_commit_one(index, wal, s, NULL))
                ok = false;
        }
    return ok;
}

size_t sf_index_session_count(const SfIndex *index)
{
    size_t count = 0;
    if (index && index->sessions)
        for (unsigned i = 0; i < SF_SESSIONS; i++)
            count += index->sessions[i].used;
    return count;
}

static bool discard_new_session(SfIndex *index, const char *path, bool existed)
{
    if (existed)
        return false;
    SfSession *s = session_find(index, path);
    if (s) {
        if (s->pending_sync)
            return false;
        session_free_storage(index, s);
        memset(s, 0, sizeof *s);
    }
    return true;
}

bool sf_index_write(SfIndex *index, SfWal *wal, const char *path,
                    uint64_t offset, const void *data, size_t len,
                    uint64_t *seq_out)
{
    if (!index || !wal || !path)
        return false;
    bool existed = session_find(index, path) != NULL;
    if (!sf_index_stage_write(index, wal, path, offset, data, len))
        return false;
    if (!session_commit_one(index, wal, session_find(index, path), seq_out)) {
        discard_new_session(index, path, existed);
        return false;
    }
    return true;
}

bool sf_index_truncate(SfIndex *index, SfWal *wal, const char *path,
                       uint64_t size, uint64_t *seq_out)
{
    if (!index || !wal || !path)
        return false;
    bool existed = session_find(index, path) != NULL;
    if (!sf_index_stage_truncate(index, wal, path, size))
        return false;
    if (!session_commit_one(index, wal, session_find(index, path), seq_out)) {
        discard_new_session(index, path, existed);
        return false;
    }
    return true;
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
    uint64_t keys = 0, key_bytes = 0;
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
    }
    uint64_t horizon = index->gc_candidate > index->gc_horizon
                           ? index->gc_candidate
                           : index->gc_horizon;
    return room_for_keys(index, keys, key_bytes, horizon);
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
            // Copy first: committing may move slots and keys under the slot.
            size_t key_len = slot->key_len, len = 0;
            const uint8_t *val = NULL;
            memcpy(key, slot_key(index, slot), key_len);
            if (slot->val_len &&
                (!slot_read(index, slot, &val, &len) || len > SF_WAL_VALUE_MAX))
                return false;
            if (len)
                memcpy(joined, val, len);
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
    if (!index || !wal || !path ||
        !path_key(dir ? 'd' : 'p', path, key, &key_len) ||
        !sf_index_session_commit(index, wal, path) ||
        sf_index_exists(index, path, &is_dir))
        return false;
    if (dir)
        return commit_synced(index, wal, SF_WAL_PUT, key, key_len, NULL, 0,
                             seq_out);
    SfIndexSlot *slot = NULL;
    bool has_base = false;
    SfStamp base = {0, 0, 0};
    if (find_path_slot(index, path, &slot) && slot->head_count) {
        // A hidden tombstone head is replaced by this create.
        base = slot->heads[slot_main_index(slot)].stamp;
        has_base = true;
    }
    return commit_file_inline(index, wal, path, NULL, 0, has_base,
                              has_base ? &base : NULL, (uint64_t)time(NULL),
                              seq_out) &&
           sf_wal_sync(wal);
}

bool sf_index_remove(SfIndex *index, SfWal *wal, const char *path,
                     uint64_t *seq_out)
{
    uint8_t file[SF_WAL_KEY_MAX], dir[SF_WAL_KEY_MAX];
    size_t key_len = 0;
    if (!index || !wal || !path_key('p', path, file, &key_len) ||
        !sf_index_session_commit(index, wal, path) ||
        has_children(index, path, key_len - 1))
        return false;
    memcpy(dir, file, key_len);
    dir[0] = 'd';
    SfIndexSlot *slot = NULL;
    bool has_file = find_path_slot(index, path, &slot) && slot->live;
    bool has_dir = live_key(index, dir, key_len);
    if (!has_file && !has_dir) {
        SfIndexSlot *cslot = NULL;
        uint32_t hidx = 0;
        if (!resolve_conflict(index, path, &cslot, &hidx))
            return false;
        char orig[SF_WAL_KEY_MAX];
        size_t olen = cslot->key_len - 1;
        memcpy(orig, slot_key(index, cslot) + 1, olen);
        orig[olen] = 0;
        SfStamp base = cslot->heads[hidx].stamp;
        return commit_file_delete(index, wal, orig, true, &base, seq_out) &&
               sf_wal_sync(wal);
    }
    bool ok = true;
    if (has_file) {
        SfStamp base = slot->heads[slot_main_index(slot)].stamp;
        ok = commit_file_delete(index, wal, path, true, &base, seq_out);
    }
    if (ok && has_dir)
        ok = sf_index_commit(index, wal, SF_WAL_DELETE, dir, key_len, NULL, 0,
                             seq_out);
    return ok && relink(index, wal, path, NULL, seq_out) && sf_wal_sync(wal);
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

// Rename is one v3 record carrying both the new name and the old-name
// tombstone. Tags and edges move in records after it.
bool sf_index_rename(SfIndex *index, SfWal *wal, const char *from,
                     const char *to, bool *busy_dir, uint64_t *seq_out)
{
    uint8_t src[SF_WAL_KEY_MAX], dst[SF_WAL_KEY_MAX];
    size_t src_len = 0, dst_len = 0;
    if (!index || !wal ||
        !sf_index_session_commit(index, wal, from) ||
        !sf_index_session_commit(index, wal, to))
        return false;
    int check = rename_check(index, from, to, src, &src_len, dst, &dst_len,
                             busy_dir);
    if (check <= 0)
        return check == 0;
    bool from_dir = false;
    if (!sf_index_exists(index, from, &from_dir))
        return false;
    if (from_dir) {
        src[0] = dst[0] = 'd';
        const SfIndexSlot *slot = find_slot(index, src, src_len);
        if (!slot || !slot->live)
            return false;
        SfStamp source_stamp = slot->heads[slot_main_index((SfIndexSlot *)slot)].stamp;
        SfIndexSlot *target = find_slot(index, dst, dst_len);
        bool has_base = target && target->head_count;
        SfStamp base = {0, 0, 0};
        if (has_base)
            base = target->heads[slot_main_index(target)].stamp;
        SfVersionKill kills[1];
        rename_kill_set(&kills[0], 'd', from, strlen(from), &source_stamp);
        size_t value_len = version_head_write(
            index, 'd', to, 0, 0, has_base, has_base ? &base : NULL, 0, true,
            kills, 1, copy_value_buf);
        if (!value_len ||
            !commit_value_at(index, wal, 'd', to, copy_value_buf, value_len,
                             seq_out))
            return false;
        return relink(index, wal, from, to, seq_out) && sf_wal_sync(wal);
    }
    // Source file: a real p slot or a derived conflict head.
    SfIndexSlot *sslot = NULL;
    uint32_t shidx = 0;
    bool source_real = false;
    bool source_conflict = false;
    char source_orig[SF_WAL_KEY_MAX];
    source_orig[0] = 0;
    if (find_path_slot(index, from, &sslot) && sslot->live) {
        shidx = slot_main_index(sslot);
        source_real = true;
    } else if (resolve_conflict(index, from, &sslot, &shidx)) {
        source_conflict = true;
        size_t olen = sslot->key_len - 1;
        memcpy(source_orig, slot_key(index, sslot) + 1, olen);
        source_orig[olen] = 0;
    } else {
        return false;
    }
    SfStamp source_stamp = sslot->heads[shidx].stamp;
    SfHead source_head = sslot->heads[shidx];
    // Target: a real existing head, a hidden tombstone, or a conflict head.
    SfIndexSlot *tslot = NULL;
    uint32_t thidx = 0;
    bool target_conflict = false;
    char target_orig[SF_WAL_KEY_MAX];
    target_orig[0] = 0;
    SfStamp target_stamp = {0, 0, 0};
    bool target_has_base = false;
    if (!raw_real_exists(index, to, &(bool){0}) &&
        resolve_conflict(index, to, &tslot, &thidx)) {
        target_conflict = true;
        size_t olen = tslot->key_len - 1;
        memcpy(target_orig, slot_key(index, tslot) + 1, olen);
        target_orig[olen] = 0;
        target_stamp = tslot->heads[thidx].stamp;
    } else {
        SfIndexSlot *real_target = NULL;
        if (find_path_slot(index, to, &real_target) &&
            real_target->head_count) {
            target_stamp =
                real_target->heads[slot_main_index(real_target)].stamp;
            target_has_base = true;
        }
    }
    SfVersionKill kills[SF_RENAME_KILLS_MAX];
    uint8_t kill_count = 0;
    if (source_real)
        rename_kill_set(&kills[kill_count++], 'p', from, strlen(from),
                        &source_stamp);
    else
        rename_kill_set(&kills[kill_count++], 'p', source_orig,
                        strlen(source_orig), &source_stamp);
    if (target_conflict &&
        !(source_conflict && !strcmp(target_orig, source_orig) &&
          target_stamp.origin == source_stamp.origin &&
          target_stamp.oseq == source_stamp.oseq &&
          target_stamp.lamport == source_stamp.lamport))
        rename_kill_set(&kills[kill_count++], 'p', target_orig,
                        strlen(target_orig), &target_stamp);
    size_t value_len = 0;
    if (!build_file_copy_value(index, wal, to, sslot, &source_head,
                               target_has_base,
                               target_has_base ? &target_stamp : NULL, kills,
                               kill_count, copy_value_buf, &value_len) ||
        !commit_value_at(index, wal, 'p', to, copy_value_buf, value_len,
                         seq_out))
        return false;
    return relink(index, wal, from, to, seq_out) && sf_wal_sync(wal);
}

static bool resolve_file_head(SfIndex *index, const char *path,
                              SfIndexSlot **slot_out, SfHead **head_out)
{
    SfIndexSlot *slot = NULL;
    if (find_path_slot(index, path, &slot) && slot->live) {
        uint32_t mi = slot_main_index(slot);
        *slot_out = slot;
        *head_out = &slot->heads[mi];
        return true;
    }
    uint32_t hidx = 0;
    if (!resolve_conflict(index, path, &slot, &hidx))
        return false;
    *slot_out = slot;
    *head_out = &slot->heads[hidx];
    return true;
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
    SfSession *s = session_find((SfIndex *)index, path);
    if (s) {
        if (s->size > 65536 || !ensure_read_buf((SfIndex *)index))
            return false;
        size_t got = 0;
        if (session_read_slice((SfIndex *)index, s, 0,
                               ((SfIndex *)index)->read_buf, (size_t)s->size,
                               &got) != SF_INDEX_READ_OK ||
            got != s->size)
            return false;
        *value = ((SfIndex *)index)->read_buf;
        *value_len = (size_t)s->size;
        return true;
    }
    SfIndexSlot *slot = NULL;
    SfHead *head = NULL;
    if (!resolve_file_head((SfIndex *)index, path, &slot, &head))
        return false;
    if (head->size > 65536 || !ensure_read_buf((SfIndex *)index))
        return false;
    size_t got = 0;
    if (version_read_slice((SfIndex *)index, slot, head, 0,
                           ((SfIndex *)index)->read_buf, (size_t)head->size,
                           &got) != SF_INDEX_READ_OK ||
        got != head->size)
        return false;
    *value = ((SfIndex *)index)->read_buf;
    *value_len = (size_t)head->size;
    return true;
}

int sf_index_read(const SfIndex *index, const char *path, uint64_t offset,
                  void *buf, size_t len, size_t *got)
{
    if (got)
        *got = 0;
    if (!index || !path || (len && !buf))
        return SF_INDEX_READ_IO;
    size_t path_len = strlen(path);
    if (!valid_path((const uint8_t *)path, path_len) ||
        path_len + 1 > SF_WAL_KEY_MAX)
        return SF_INDEX_READ_MISSING;
    SfSession *s = session_find((SfIndex *)index, path);
    if (s)
        return session_read_slice((SfIndex *)index, s, offset, buf, len, got);
    SfIndexSlot *slot = NULL;
    SfHead *head = NULL;
    if (!resolve_file_head((SfIndex *)index, path, &slot, &head))
        return SF_INDEX_READ_MISSING;
    return version_read_slice((SfIndex *)index, slot, head, offset, buf, len,
                              got);
}

bool sf_index_size(const SfIndex *index, const char *path, uint64_t *size)
{
    if (!index || !path || !size)
        return false;
    size_t len = strlen(path);
    if (!valid_path((const uint8_t *)path, len) ||
        len + 1 > SF_WAL_KEY_MAX)
        return false;
    SfSession *s = session_find((SfIndex *)index, path);
    if (s) {
        *size = s->size;
        return true;
    }
    SfIndexSlot *slot = NULL;
    SfHead *head = NULL;
    if (!resolve_file_head((SfIndex *)index, path, &slot, &head))
        return false;
    *size = head->size;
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
    if (raw_real_exists(index, path, is_dir))
        return true;
    SfIndexSlot *slot = NULL;
    uint32_t hidx = 0;
    if (resolve_conflict((SfIndex *)index, path, &slot, &hidx)) {
        *is_dir = false;
        return true;
    }
    return false;
}

static uint64_t path_hash64(const uint8_t *path, size_t len)
{
    uint64_t hash = UINT64_C(1469598103934665603);
    for (size_t i = 0; i < len; i++) {
        hash ^= path[i];
        hash *= UINT64_C(1099511628211);
    }
    return hash;
}

bool sf_index_generation(const SfIndex *index, const char *path,
                         uint64_t *generation)
{
    if (!index || !path || !generation)
        return false;
    size_t len = strlen(path);
    if (!valid_path((const uint8_t *)path, len) ||
        len + 1 > SF_WAL_KEY_MAX)
        return false;
    bool is_dir = false;
    if (raw_real_exists(index, path, &is_dir)) {
        SfIndexSlot *dslot =
            find_kind_slot((SfIndex *)index, 'd', (const uint8_t *)path, len);
        SfIndexSlot *pslot =
            find_kind_slot((SfIndex *)index, 'p', (const uint8_t *)path, len);
        bool d_live = dslot && dslot->live;
        bool p_live = pslot && pslot->live;
        const SfIndexSlot *slot = NULL;
        if (is_dir && d_live)
            slot = dslot;
        else if (p_live)
            slot = pslot;
        else if (d_live)
            slot = dslot;
        if (!slot) {
            *generation = 0; // implicit directory
            return true;
        }
        *generation =
            slot->has_generation ? stamp_token(&slot->generation) : 0;
        return true;
    }
    SfIndexSlot *slot = NULL;
    uint32_t hidx = 0;
    if (!resolve_conflict((SfIndex *)index, path, &slot, &hidx))
        return false;
    *generation = stamp_token(&slot->heads[hidx].stamp);
    return true;
}

bool sf_index_find_long_path(const SfIndex *index, uint64_t hash, size_t len,
                             const uint8_t *tail, size_t tail_len, char *out)
{
    if (!index || !out || !tail || !len || len < tail_len ||
        len >= SF_WAL_KEY_MAX)
        return false;
    bool found = false;
    for (uint32_t i = 0; i < index->entry_count; i++) {
        const SfIndexSlot *slot = &index->slots[i];
        if (!slot->live || slot->key_len < 2)
            continue;
        const uint8_t *key = slot_key(index, slot);
        if (key[0] != 'p' && key[0] != 'd')
            continue;
        const uint8_t *path = key + 1;
        size_t path_len = slot->key_len - 1;
        if (path_len < len || (path_len > len && path[len] != '/') ||
            memcmp(path + len - tail_len, tail, tail_len) ||
            path_hash64(path, len) != hash)
            continue;
        if (found && memcmp(out, path, len))
            return false;
        memcpy(out, path, len);
        found = true;
    }
    SlotOseqCache cache = {(SfIndex *)index, NULL, true, false};
    char derived[SF_WAL_KEY_MAX];
    for (uint32_t i = 0; i < index->entry_count && !found; i++) {
        const SfIndexSlot *slot = &index->slots[i];
        if (!slot->live || slot->key_len < 3 ||
            slot_key(index, slot)[0] != 'p')
            continue;
        uint32_t main_idx = slot_main_index(slot);
        bool oseq = slot_oseq_cached(&cache, i);
        for (uint32_t h = 0; h < slot->head_count; h++) {
            if (h == main_idx || !slot->heads[h].live)
                continue;
            if (!conflict_full_path(index, slot, h, oseq, derived,
                                    sizeof derived, &cache))
                continue;
            size_t dlen = strlen(derived);
            if (dlen != len ||
                memcmp(derived + len - tail_len, tail, tail_len) ||
                path_hash64((const uint8_t *)derived, len) != hash)
                continue;
            if (found && memcmp(out, derived, len)) {
                slot_oseq_done(&cache);
                return false;
            }
            memcpy(out, derived, len);
            found = true;
            break;
        }
    }
    slot_oseq_done(&cache);
    if (found)
        out[len] = 0;
    return found;
}

uint64_t sf_index_stamp(const SfIndex *index, const char *path)
{
    size_t len = path ? strlen(path) : 0;
    if (!index || !valid_path((const uint8_t *)path, len))
        return 0;
    uint64_t stamp = 0;
    for (uint32_t i = 0; i < index->entry_count; i++) {
        const SfIndexSlot *slot = &index->slots[i];
        if (!slot->head_count)
            continue;
        const uint8_t *key = slot_key(index, slot);
        size_t key_path = slot->key_len ? slot->key_len - 1 : 0;
        uint64_t top = slot->heads[0].stamp.lamport;
        if (!key_path || (key[0] != 'p' && key[0] != 'd') || top <= stamp)
            continue;
        if (len == 1 || (key_path >= len && !memcmp(key + 1, path, len) &&
                         (key_path == len || key[1 + len] == '/')))
            stamp = top;
    }
    if (!stamp) {
        SfIndexSlot *slot = NULL;
        uint32_t hidx = 0;
        if (resolve_conflict((SfIndex *)index, path, &slot, &hidx))
            stamp = slot->heads[hidx].stamp.lamport;
    }
    return stamp;
}

uint64_t sf_index_mtime(const SfIndex *index, const char *path)
{
    if (!index || !path)
        return 0;
    SfIndexSlot *slot = NULL;
    SfHead *head = NULL;
    if (!resolve_file_head((SfIndex *)index, path, &slot, &head) || !head->live)
        return 0;
    return head->kind == 3 ? head->mtime : 0;
}

bool sf_index_conflicts(const SfIndex *index, SfConflictFn emit, void *ctx)
{
    if (!index || !emit)
        return false;
    char full[SF_WAL_KEY_MAX], orig[SF_WAL_KEY_MAX];
    SlotOseqCache cache = {(SfIndex *)index, NULL, true, false};
    for (uint32_t i = 0; i < index->entry_count; i++) {
        const SfIndexSlot *slot = &index->slots[i];
        if (!slot->live || slot->key_len < 3)
            continue;
        const uint8_t *key = slot_key(index, slot);
        if (key[0] != 'p')
            continue;
        uint32_t main_idx = slot_main_index(slot);
        size_t plen = slot->key_len - 1;
        if (plen >= sizeof orig)
            continue;
        memcpy(orig, key + 1, plen);
        orig[plen] = 0;
        bool oseq = slot_conflict_oseq(slot);
        for (uint32_t h = 0; h < slot->head_count; h++) {
            if (h == main_idx || !slot->heads[h].live)
                continue;
            uint32_t origin = slot->heads[h].stamp.origin;
            uint64_t oseq_head = slot->heads[h].stamp.oseq;
            uint64_t mtime = slot->heads[h].mtime;
            if (!conflict_full_path(index, slot, h, oseq, full, sizeof full,
                                    &cache)) {
                char fallback[SF_WAL_KEY_MAX + 1];
                size_t len = strlen(orig);
                memcpy(fallback, orig, len);
                fallback[len] = '.';
                fallback[len + 1] = 0;
                emit(ctx, fallback, orig, false, origin, oseq_head, mtime);
                continue;
            }
            bool is_dir = false;
            bool hidden = raw_real_exists(index, full, &is_dir);
            emit(ctx, full, orig, hidden, origin, oseq_head, mtime);
        }
    }
    slot_oseq_done(&cache);
    return true;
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

static int entry_order(const void *a, const void *b)
{
    return name_order(a, b);
}

static bool grow_list(SfIndex *index, SfIndexEntry **list, uint32_t *cap,
                      size_t need)
{
    if (need <= *cap)
        return true;
    size_t cap_now = *cap ? *cap : 16;
    while (cap_now < need) {
        if (cap_now > UINT32_MAX / 2 / sizeof(SfIndexEntry))
            return false;
        cap_now *= 2;
    }
    uint64_t old_bytes = (uint64_t)*cap * sizeof(SfIndexEntry);
    uint64_t new_bytes = (uint64_t)cap_now * sizeof(SfIndexEntry);
    if (!index_charge(index, new_bytes - old_bytes))
        return false;
    SfIndexEntry *grown =
        index_realloc(index, *list, (size_t)new_bytes);
    if (!grown) {
        index_uncharge(index, new_bytes - old_bytes);
        return false;
    }
    *list = grown;
    *cap = (uint32_t)cap_now;
    return true;
}

static bool grow_derived(SfIndex *index, size_t need)
{
    if (need <= index->derived_cap)
        return true;
    size_t cap = index->derived_cap ? index->derived_cap : 256;
    while (cap < need) {
        if (cap > UINT32_MAX / 2)
            return false;
        cap *= 2;
    }
    uint64_t old_bytes = index->derived_cap;
    if (!index_charge(index, (uint64_t)cap - old_bytes))
        return false;
    char *grown = index_realloc(index, index->derived, cap);
    if (!grown) {
        index_uncharge(index, (uint64_t)cap - old_bytes);
        return false;
    }
    index->derived = grown;
    index->derived_cap = (uint32_t)cap;
    return true;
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
    SfIndex *mutable_index = (SfIndex *)index;
    size_t extras = 0;
    for (uint32_t i = 0; i < index->entry_count; i++) {
        const SfIndexSlot *slot = &index->slots[i];
        if (!slot->live || slot->key_len < 3 ||
            slot_key(index, slot)[0] != 'p')
            continue;
        uint32_t main_idx = slot_main_index(slot);
        for (uint32_t h = 0; h < slot->head_count; h++)
            if (h != main_idx && slot->heads[h].live)
                extras++;
    }
    if (!grow_list(mutable_index, &mutable_index->list_stage,
                   &mutable_index->stage_cap, index->entry_count + extras) ||
        !grow_derived(mutable_index, extras * 256))
        return false;
    mutable_index->derived_used = 0;
    SfIndexEntry *stage = mutable_index->list_stage;
    size_t raw = 0;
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
        stage[raw].name = rest;
        stage[raw].name_len = name_len;
        stage[raw].type = type;
        raw++;
    }
    if (raw > 1)
        qsort(stage, raw, sizeof *stage, entry_order);
    size_t used = 0;
    for (size_t i = 0; i < raw; i++) {
        if (used && same_name(&stage[used - 1], stage[i].name,
                              stage[i].name_len)) {
            if (stage[i].type == SF_INDEX_DIR)
                stage[used - 1].type = SF_INDEX_DIR;
            continue;
        }
        stage[used++] = stage[i];
    }
    // Derived conflict names are children of their real path's directory;
    // a real entry with the same name hides the derived one.
    SlotOseqCache cache = {mutable_index, NULL, true, false};
    for (uint32_t i = 0; i < index->entry_count; i++) {
        const SfIndexSlot *slot = &index->slots[i];
        if (!slot->live || slot->key_len < 3 ||
            slot_key(index, slot)[0] != 'p')
            continue;
        const uint8_t *path = slot_key(index, slot) + 1;
        size_t path_len = slot->key_len - 1;
        const uint8_t *slashp = NULL;
        for (size_t k = path_len; k > 0; k--)
            if (path[k - 1] == '/') {
                slashp = path + k - 1;
                break;
            }
        if (!slashp)
            continue;
        size_t par_len = slashp == path ? 1 : (size_t)(slashp - path);
        bool in_dir = dir_len == 1
                          ? par_len == 1
                          : (par_len == dir_len &&
                             !memcmp(path, dir, dir_len));
        if (!in_dir)
            continue;
        uint32_t main_idx = slot_main_index(slot);
        bool oseq = slot_conflict_oseq(slot);
        for (uint32_t h = 0; h < slot->head_count; h++) {
            if (h == main_idx || !slot->heads[h].live)
                continue;
            size_t avail = mutable_index->derived_cap -
                           mutable_index->derived_used;
            if (avail < 256)
                break;
            char *name =
                mutable_index->derived + mutable_index->derived_used;
            if (!conflict_basename(index, slot, h, oseq, name, 256, &cache))
                continue;
            size_t nlen = strlen(name);
            bool hidden = false;
            for (size_t k = 0; k < used; k++)
                if (same_name(&stage[k], (const uint8_t *)name, nlen)) {
                    hidden = true;
                    break;
                }
            if (hidden)
                continue;
            mutable_index->derived_used += nlen + 1;
            stage[raw].name = (const uint8_t *)name;
            stage[raw].name_len = nlen;
            stage[raw].type = SF_INDEX_FILE;
            raw++;
            used++;
        }
    }
    slot_oseq_done(&cache);
    // Derived names were checked against the sorted real list; sort all
    // again in case their order shifted among themselves.
    if (raw > 1)
        qsort(stage, raw, sizeof *stage, entry_order);
    used = 0;
    for (size_t i = 0; i < raw; i++) {
        if (used && same_name(&stage[used - 1], stage[i].name,
                              stage[i].name_len)) {
            if (stage[i].type == SF_INDEX_DIR)
                stage[used - 1].type = SF_INDEX_DIR;
            continue;
        }
        stage[used++] = stage[i];
    }
    if (used > capacity) {
        *count = capacity;
        return false;
    }
    if (used)
        memcpy(entries, stage, used * sizeof *entries);
    *count = used;
    return true;
}

bool sf_index_list_scratch(SfIndex *index, const char *dir, size_t *count)
{
    if (!index || !dir || !count)
        return false;
    for (;;) {
        if (!grow_list(index, &index->list, &index->list_cap, 16))
            return false;
        size_t got = 0;
        if (sf_index_list(index, dir, index->list, index->list_cap, &got)) {
            *count = got;
            return true;
        }
        if (got < index->list_cap)
            return false; // not a capacity shortfall
        if (!grow_list(index, &index->list, &index->list_cap,
                       (size_t)index->list_cap * 2))
            return false;
    }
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
