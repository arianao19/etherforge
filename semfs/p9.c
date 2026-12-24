#include "p9.h"

#include <string.h>

typedef struct {
    const uint8_t *data;
    size_t len, pos;
    bool ok;
} Reader;

static uint16_t le16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (uint16_t)p[1] << 8);
}

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 |
           (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t le64(const uint8_t *p)
{
    return (uint64_t)le32(p) | (uint64_t)le32(p + 4) << 32;
}

static void store16(uint8_t *p, uint16_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
}

static void store32(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
    p[2] = (uint8_t)(value >> 16);
    p[3] = (uint8_t)(value >> 24);
}

static void store64(uint8_t *p, uint64_t value)
{
    store32(p, (uint32_t)value);
    store32(p + 4, (uint32_t)(value >> 32));
}

static bool put_bytes(uint8_t *buf, size_t cap, size_t *pos,
                      const void *data, size_t len)
{
    if (*pos > cap || len > cap - *pos)
        return false;
    if (len)
        memcpy(buf + *pos, data, len);
    *pos += len;
    return true;
}

static bool put8(uint8_t *buf, size_t cap, size_t *pos, uint8_t value)
{
    return put_bytes(buf, cap, pos, &value, 1);
}

static bool put16(uint8_t *buf, size_t cap, size_t *pos, uint16_t value)
{
    uint8_t bytes[2];
    store16(bytes, value);
    return put_bytes(buf, cap, pos, bytes, sizeof bytes);
}

static bool put32(uint8_t *buf, size_t cap, size_t *pos, uint32_t value)
{
    uint8_t bytes[4];
    store32(bytes, value);
    return put_bytes(buf, cap, pos, bytes, sizeof bytes);
}

static bool put64(uint8_t *buf, size_t cap, size_t *pos, uint64_t value)
{
    uint8_t bytes[8];
    store64(bytes, value);
    return put_bytes(buf, cap, pos, bytes, sizeof bytes);
}

static bool put_string(uint8_t *buf, size_t cap, size_t *pos,
                       const void *text, size_t len)
{
    return len <= 0xffff && put16(buf, cap, pos, (uint16_t)len) &&
           put_bytes(buf, cap, pos, text, len);
}

static uint8_t read8(Reader *r)
{
    if (!r->ok || r->pos >= r->len) {
        r->ok = false;
        return 0;
    }
    return r->data[r->pos++];
}

static uint16_t read16(Reader *r)
{
    if (!r->ok || r->len - r->pos < 2) {
        r->ok = false;
        return 0;
    }
    uint16_t value = le16(r->data + r->pos);
    r->pos += 2;
    return value;
}

static uint32_t read32(Reader *r)
{
    if (!r->ok || r->len - r->pos < 4) {
        r->ok = false;
        return 0;
    }
    uint32_t value = le32(r->data + r->pos);
    r->pos += 4;
    return value;
}

static uint64_t read64(Reader *r)
{
    if (!r->ok || r->len - r->pos < 8) {
        r->ok = false;
        return 0;
    }
    uint64_t value = le64(r->data + r->pos);
    r->pos += 8;
    return value;
}

static bool read_string(Reader *r, const uint8_t **text, size_t *len)
{
    uint16_t size = read16(r);
    if (!r->ok || r->len - r->pos < size) {
        r->ok = false;
        return false;
    }
    *text = r->data + r->pos;
    *len = size;
    r->pos += size;
    return true;
}

static bool reply_error(uint8_t *out, size_t cap, uint16_t tag,
                        const char *message, size_t *out_len)
{
    if (cap < 7)
        return false;
    size_t pos = 7;
    out[4] = SF_P9_RERROR;
    store16(out + 5, tag);
    if (!put_string(out, cap, &pos, message, strlen(message)))
        return false;
    store32(out, (uint32_t)pos);
    *out_len = pos;
    return true;
}

static bool reply_start(uint8_t *out, size_t cap, uint8_t type,
                        uint16_t tag, size_t *pos)
{
    if (cap < 7)
        return false;
    out[4] = type;
    store16(out + 5, tag);
    *pos = 7;
    return true;
}

static bool reply_done(uint8_t *out, size_t *pos, size_t *out_len)
{
    if (*pos > UINT32_MAX)
        return false;
    store32(out, (uint32_t)*pos);
    *out_len = *pos;
    return true;
}

static uint64_t qid_path(const char *path, size_t len)
{
    uint64_t hash = UINT64_C(1469598103934665603);
    for (size_t i = 0; i < len; i++) {
        hash ^= (uint8_t)path[i];
        hash *= UINT64_C(1099511628211);
    }
    return hash;
}

static SfP9Qid qid_make(const char *path, size_t len, bool is_dir)
{
    SfP9Qid qid = {is_dir ? 0x80 : 0, 0, qid_path(path, len)};
    return qid;
}

static bool put_qid(uint8_t *buf, size_t cap, size_t *pos, SfP9Qid qid)
{
    return put8(buf, cap, pos, qid.type) &&
           put32(buf, cap, pos, qid.version) &&
           put64(buf, cap, pos, qid.path);
}

static bool encode_stat(uint8_t *buf, size_t cap, size_t *pos,
                        const char *path, const uint8_t *name,
                        size_t name_len, bool is_dir, uint64_t length,
                        uint32_t mtime_sec)
{
    size_t start = *pos;
    if (!put16(buf, cap, pos, 0) || !put16(buf, cap, pos, 0) ||
        !put32(buf, cap, pos, 0))
        return false;
    SfP9Qid qid = qid_make(path, strlen(path), is_dir);
    uint32_t mode = (is_dir ? UINT32_C(0x80000000) : 0) |
                    (is_dir ? 0755u : 0644u);
    if (!put_qid(buf, cap, pos, qid) || !put32(buf, cap, pos, mode) ||
        !put32(buf, cap, pos, mtime_sec) || !put32(buf, cap, pos, mtime_sec) ||
        !put64(buf, cap, pos, length) ||
        !put_string(buf, cap, pos, name, name_len) ||
        !put_string(buf, cap, pos, "semfs", 5) ||
        !put_string(buf, cap, pos, "semfs", 5) ||
        !put_string(buf, cap, pos, "semfs", 5))
        return false;
    size_t body = *pos - start - 2;
    if (body > 0xffff)
        return false;
    store16(buf + start, (uint16_t)body);
    return true;
}

static SfP9Fid *fid_find(SfP9Session *session, uint32_t fid)
{
    for (unsigned i = 0; i < SF_P9_MAX_FIDS; i++)
        if (session->fids[i].used && session->fids[i].fid == fid)
            return &session->fids[i];
    return NULL;
}

static bool fid_generation(const SfP9Session *session, const char *path,
                           uint64_t *generation)
{
    return sf_index_generation(session->index, path, generation);
}

static bool fid_current(const SfP9Session *session, const SfP9Fid *entry)
{
    return entry->path_len &&
           sf_index_generation_is(session->index, entry->path,
                                  entry->generation);
}

static SfP9Fid *fid_alloc(SfP9Session *session, uint32_t fid,
                          const char *path, size_t path_len,
                          uint64_t generation)
{
    if (fid_find(session, fid) || !path_len || path_len >= SF_P9_PATH_MAX)
        return NULL;
    for (unsigned i = 0; i < SF_P9_MAX_FIDS; i++) {
        SfP9Fid *fid_entry = &session->fids[i];
        if (fid_entry->used)
            continue;
        memset(fid_entry, 0, sizeof *fid_entry);
        fid_entry->used = true;
        fid_entry->fid = fid;
        fid_entry->generation = generation;
        memcpy(fid_entry->path, path, path_len);
        fid_entry->path[path_len] = 0;
        fid_entry->path_len = path_len;
        return fid_entry;
    }
    return NULL;
}

static bool valid_component(const uint8_t *name, size_t len)
{
    if (!len || memchr(name, '/', len) || memchr(name, 0, len))
        return false;
    if ((len == 1 && name[0] == '.') ||
        (len == 2 && name[0] == '.' && name[1] == '.'))
        return false;
    return true;
}

static bool append_component(const char *path, size_t path_len,
                             const uint8_t *name, size_t name_len,
                             char *out, size_t *out_len)
{
    if (!valid_component(name, name_len) || path_len >= SF_P9_PATH_MAX)
        return false;
    size_t needed = path_len + (path_len == 1 ? 0 : 1) + name_len;
    if (needed >= SF_P9_PATH_MAX)
        return false;
    memcpy(out, path, path_len);
    size_t pos = path_len;
    if (path_len != 1)
        out[pos++] = '/';
    memcpy(out + pos, name, name_len);
    pos += name_len;
    out[pos] = 0;
    *out_len = pos;
    return true;
}

static bool stat_for_path(SfP9Session *session, uint8_t *buf, size_t cap,
                          size_t *pos, const char *path,
                          const uint8_t *name, size_t name_len)
{
    bool is_dir = false;
    if (!sf_index_exists(session->index, path, &is_dir))
        return false;
    uint64_t length = 0;
    uint64_t mtime = 0;
    if (!is_dir) {
        if (!sf_index_size(session->index, path, &length))
            return false;
        mtime = sf_index_mtime(session->index, path);
        if (!mtime)
            mtime = (uint32_t)sf_index_stamp(session->index, path);
    }
    return encode_stat(buf, cap, pos, path, name, name_len, is_dir, length,
                       (uint32_t)mtime);
}

static bool name_of_path(const char *path, size_t path_len,
                         const uint8_t **name, size_t *name_len)
{
    if (path_len == 1) {
        *name = (const uint8_t *)"/";
        *name_len = 1;
        return true;
    }
    const char *slash = strrchr(path, '/');
    if (!slash)
        return false;
    *name = (const uint8_t *)(slash + 1);
    *name_len = path_len - (size_t)(slash + 1 - path);
    return *name_len > 0;
}

bool sf_p9_init(SfP9Session *session, SfWal *wal, SfIndex *index)
{
    if (!session || !wal || !index)
        return false;
    memset(session, 0, sizeof *session);
    session->wal = wal;
    session->index = index;
    session->msize = SF_P9_MAX_MSG;
    return true;
}

static bool handle_version(SfP9Session *session, Reader *r, uint8_t *out,
                           size_t cap, uint16_t tag, size_t *out_len)
{
    uint32_t msize = read32(r);
    const uint8_t *version = NULL;
    size_t version_len = 0;
    if (!read_string(r, &version, &version_len) || version_len < 6 ||
        memcmp(version, "9P2000", 6))
        return reply_error(out, cap, tag, "unknown version", out_len);
    if (msize < 256)
        return reply_error(out, cap, tag, "msize too small", out_len);
    // Tversion starts a new session (version(5)): all fids are clunked,
    // and clunk commits any fid that wrote or truncated.
    for (unsigned i = 0; i < SF_P9_MAX_FIDS; i++) {
        SfP9Fid *f = &session->fids[i];
        if (f->used && f->dirty &&
            !sf_index_session_commit(session->index, session->wal, f->path))
            return reply_error(out, cap, tag, "commit failed", out_len);
    }
    memset(session->fids, 0, sizeof session->fids);
    session->msize = msize < SF_P9_MAX_MSG ? msize : SF_P9_MAX_MSG;
    size_t pos = 0;
    if (!reply_start(out, cap, SF_P9_RVERSION, tag, &pos) ||
        !put32(out, cap, &pos, session->msize) ||
        !put_string(out, cap, &pos, "9P2000", 6))
        return false;
    return reply_done(out, &pos, out_len);
}

static const SfP9Qid status_qid = {0, 0, UINT64_MAX};

static bool attach_status(SfP9Session *session, uint32_t fid, uint8_t *out,
                          size_t cap, uint16_t tag, size_t *out_len)
{
    SfP9Fid *entry = fid_alloc(session, fid, "/", 1, 0);
    if (!entry)
        return reply_error(out, cap, tag, "fid in use", out_len);
    entry->status = true;
    entry->path[0] = 0;
    entry->path_len = 0;
    size_t pos = 0;
    if (!reply_start(out, cap, SF_P9_RATTACH, tag, &pos) ||
        !put_qid(out, cap, &pos, status_qid))
        return false;
    return reply_done(out, &pos, out_len);
}

static bool open_status(SfP9Session *session, SfP9Fid *entry, uint8_t mode,
                        uint8_t *out, size_t cap, uint16_t tag,
                        size_t *out_len)
{
    if (mode != 0)
        return reply_error(out, cap, tag, "bad mode", out_len);
    session->status(session->status_ctx, session->status_text,
                    sizeof session->status_text);
    entry->open = true;
    size_t pos = 0;
    if (!reply_start(out, cap, SF_P9_ROPEN, tag, &pos) ||
        !put_qid(out, cap, &pos, status_qid) || !put32(out, cap, &pos, 0))
        return false;
    return reply_done(out, &pos, out_len);
}

static bool read_status(const SfP9Session *session, uint64_t offset,
                        uint32_t count, uint8_t *out, size_t cap, uint16_t tag,
                        size_t *out_len)
{
    size_t len = strlen(session->status_text);
    size_t start = offset < len ? (size_t)offset : len;
    size_t n = len - start < count ? len - start : count;
    if (cap < 11)
        return false;
    if (n > cap - 11)
        n = cap - 11;
    size_t pos = 0;
    if (!reply_start(out, cap, SF_P9_RREAD, tag, &pos) ||
        !put32(out, cap, &pos, (uint32_t)n) ||
        !put_bytes(out, cap, &pos,
                   (const uint8_t *)session->status_text + start, n))
        return false;
    return reply_done(out, &pos, out_len);
}

static bool handle_attach(SfP9Session *session, Reader *r, uint8_t *out,
                          size_t cap, uint16_t tag, size_t *out_len)
{
    uint32_t fid = read32(r), afid = read32(r);
    const uint8_t *uname = NULL, *aname = NULL;
    size_t uname_len = 0, aname_len = 0;
    if (!read_string(r, &uname, &uname_len) ||
        !read_string(r, &aname, &aname_len))
        return reply_error(out, cap, tag, "bad attach", out_len);
    (void)uname;
    (void)uname_len;
    if (afid != SF_P9_NOFID)
        return reply_error(out, cap, tag, "auth not supported", out_len);
    if (session->status && aname_len == 6 && !memcmp(aname, "status", 6))
        return attach_status(session, fid, out, cap, tag, out_len);
    if (aname_len && !(aname_len == 1 && aname[0] == '/'))
        return reply_error(out, cap, tag, "bad aname", out_len);
    uint64_t generation = 0;
    (void)fid_generation(session, "/", &generation);
    if (!fid_alloc(session, fid, "/", 1, generation))
        return reply_error(out, cap, tag, "fid in use", out_len);
    size_t pos = 0;
    SfP9Qid qid = qid_make("/", 1, true);
    if (!reply_start(out, cap, SF_P9_RATTACH, tag, &pos) ||
        !put_qid(out, cap, &pos, qid))
        return false;
    return reply_done(out, &pos, out_len);
}

static bool handle_walk(SfP9Session *session, Reader *r, uint8_t *out,
                        size_t cap, uint16_t tag, size_t *out_len)
{
    uint32_t fid = read32(r), newfid = read32(r);
    uint16_t count = read16(r);
    if (!r->ok)
        return reply_error(out, cap, tag, "bad walk", out_len);
    if (count > 16) // MAXWELEM, walk(5)
        return reply_error(out, cap, tag, "too many names", out_len);
    SfP9Fid *base = fid_find(session, fid);
    if (!base || base->open || !base->path_len ||
        (newfid != fid && fid_find(session, newfid)))
        return reply_error(out, cap, tag, "bad fid", out_len);
    if (!fid_current(session, base))
        return reply_error(out, cap, tag, "Stale file handle", out_len);
    char path[SF_P9_PATH_MAX];
    size_t path_len = base->path_len;
    memcpy(path, base->path, path_len + 1);
    SfP9Qid qids[16];
    uint16_t walked = 0;
    for (uint16_t i = 0; i < count; i++) {
        const uint8_t *name = NULL;
        size_t name_len = 0;
        if (!read_string(r, &name, &name_len))
            return reply_error(out, cap, tag, "bad walk name", out_len);
        char next[SF_P9_PATH_MAX];
        size_t next_len = 0;
        if (!append_component(path, path_len, name, name_len, next,
                              &next_len))
            break;
        bool is_dir = false;
        if (!sf_index_exists(session->index, next, &is_dir))
            break;
        memcpy(path, next, next_len + 1);
        path_len = next_len;
        qids[walked++] = qid_make(path, path_len, is_dir);
    }
    // walk(5): the first name failing is an error; a later one is a short walk.
    if (count && !walked)
        return reply_error(out, cap, tag, "file does not exist", out_len);
    if (walked == count) {
        uint64_t generation = base->generation;
        if (count)
            (void)fid_generation(session, path, &generation);
        if (newfid == fid) { // walk in place
            memcpy(base->path, path, path_len + 1);
            base->path_len = path_len;
            base->generation = generation;
        } else if (!fid_alloc(session, newfid, path, path_len, generation)) {
            return reply_error(out, cap, tag, "fid full", out_len);
        }
    }
    size_t pos = 0;
    if (!reply_start(out, cap, SF_P9_RWALK, tag, &pos) ||
        !put16(out, cap, &pos, walked))
        return false;
    for (uint16_t i = 0; i < walked; i++)
        if (!put_qid(out, cap, &pos, qids[i]))
            return false;
    return reply_done(out, &pos, out_len);
}

static bool handle_open(SfP9Session *session, Reader *r, uint8_t *out,
                        size_t cap, uint16_t tag, size_t *out_len)
{
    uint32_t fid = read32(r);
    uint8_t mode = read8(r);
    if (!r->ok)
        return reply_error(out, cap, tag, "bad open", out_len);
    SfP9Fid *entry = fid_find(session, fid);
    if (!entry || entry->open)
        return reply_error(out, cap, tag, "bad fid", out_len);
    if (entry->status)
        return open_status(session, entry, mode, out, cap, tag, out_len);
    if (!entry->path_len)
        return reply_error(out, cap, tag, "bad fid", out_len);
    if (!fid_current(session, entry))
        return reply_error(out, cap, tag, "Stale file handle", out_len);
    bool is_dir = false;
    if (!sf_index_exists(session->index, entry->path, &is_dir))
        return reply_error(out, cap, tag, "not found", out_len);
    unsigned access = mode & 3u;
    bool trunc = mode & SF_P9_OTRUNC;
    if ((mode & ~(3u | SF_P9_OTRUNC)) || access > 2 ||
        (is_dir && (access != 0 || trunc)) || (trunc && access == 0))
        return reply_error(out, cap, tag, "bad mode", out_len);
    if (trunc && !sf_index_stage_truncate(session->index, session->wal,
                                          entry->path, 0))
        return reply_error(out, cap, tag, "truncate failed", out_len);
    entry->open = true;
    entry->is_dir = is_dir;
    entry->mode = access;
    if (trunc)
        entry->dirty = true;
    size_t pos = 0;
    SfP9Qid qid = qid_make(entry->path, entry->path_len, is_dir);
    if (!reply_start(out, cap, SF_P9_ROPEN, tag, &pos) ||
        !put_qid(out, cap, &pos, qid) || !put32(out, cap, &pos, 0))
        return false;
    return reply_done(out, &pos, out_len);
}

static bool handle_stat(SfP9Session *session, Reader *r, uint8_t *out,
                        size_t cap, uint16_t tag, size_t *out_len)
{
    uint32_t fid = read32(r);
    if (!r->ok)
        return reply_error(out, cap, tag, "bad stat", out_len);
    SfP9Fid *entry = fid_find(session, fid);
    if (!entry || !entry->path_len)
        return reply_error(out, cap, tag, "bad fid", out_len);
    if (!fid_current(session, entry))
        return reply_error(out, cap, tag, "Stale file handle", out_len);
    const uint8_t *name = NULL;
    size_t name_len = 0;
    if (!name_of_path(entry->path, entry->path_len, &name, &name_len))
        return reply_error(out, cap, tag, "bad path", out_len);
    size_t pos = 0;
    // Rstat is nstat[2] stat[nstat]; stat repeats its own size (stat(5)).
    if (!reply_start(out, cap, SF_P9_RSTAT, tag, &pos) ||
        !put16(out, cap, &pos, 0))
        return false;
    size_t stat_start = pos;
    if (!stat_for_path(session, out, cap, &pos, entry->path, name,
                       name_len))
        return reply_error(out, cap, tag, "stat failed", out_len);
    store16(out + stat_start - 2, (uint16_t)(pos - stat_start));
    return reply_done(out, &pos, out_len);
}

static bool read_directory(SfP9Session *session, SfP9Fid *entry,
                           uint64_t offset, uint32_t count, uint8_t *out,
                           size_t cap, uint16_t tag, size_t *out_len)
{
    size_t child_count = 0;
    if (!sf_index_list_scratch(session->index, entry->path, &child_count))
        return reply_error(out, cap, tag, "list failed", out_len);
    const SfIndexEntry *children = session->index->list;
    // 9P directory reads return whole stat entries, and offset is 0 or where
    // the last read ended (read(5)). Names are sorted: continuing after the
    // last one sent keeps every other entry while the directory changes.
    if (offset && offset != entry->dir_offset)
        return reply_error(out, cap, tag, "bad dir offset", out_len);
    size_t after = offset ? strlen(entry->dir_last) : 0;
    const SfIndexEntry *last = NULL;
    size_t limit = cap - 11 < count ? cap - 11 : count;
    size_t pos = 11;
    out[4] = SF_P9_RREAD;
    store16(out + 5, tag);
    for (size_t i = 0; i < child_count; i++) {
        const SfIndexEntry *e = &children[i];
        size_t common = e->name_len < after ? e->name_len : after;
        int order = memcmp(e->name, entry->dir_last, common);
        if (order < 0 || (!order && after && e->name_len <= after))
            continue;
        char child[SF_P9_PATH_MAX];
        size_t child_len = 0;
        if (!append_component(entry->path, entry->path_len, e->name,
                              e->name_len, child, &child_len))
            return reply_error(out, cap, tag, "path too long", out_len);
        size_t start = pos;
        if (!stat_for_path(session, out, cap, &pos, child, e->name,
                           e->name_len) ||
            pos - 11 > limit) {
            pos = start;
            if (start == 11)
                return reply_error(out, cap, tag, "count too small", out_len);
            break;
        }
        last = e;
    }
    size_t data_len = pos - 11;
    if (last) {
        memcpy(entry->dir_last, last->name, last->name_len);
        entry->dir_last[last->name_len] = 0;
    }
    entry->dir_offset = offset + data_len;
    size_t data_pos = 7;
    if (!put32(out, cap, &data_pos, (uint32_t)data_len))
        return false;
    data_pos = 11 + data_len;
    return reply_done(out, &data_pos, out_len);
}

static bool handle_read(SfP9Session *session, Reader *r, uint8_t *out,
                        size_t cap, uint16_t tag, size_t *out_len)
{
    uint32_t fid = read32(r);
    uint64_t offset = read64(r);
    uint32_t count = read32(r);
    if (!r->ok)
        return reply_error(out, cap, tag, "bad read", out_len);
    SfP9Fid *entry = fid_find(session, fid);
    if (!entry || !entry->open)
        return reply_error(out, cap, tag, "bad fid", out_len);
    if (entry->status)
        return read_status(session, offset, count, out, cap, tag, out_len);
    if (!fid_current(session, entry))
        return reply_error(out, cap, tag, "Stale file handle", out_len);
    if (entry->is_dir)
        return read_directory(session, entry, offset, count, out, cap, tag,
                              out_len);
    if (entry->mode == 1)
        return reply_error(out, cap, tag, "not open for read", out_len);
    uint64_t value_len = 0;
    if (!sf_index_size(session->index, entry->path, &value_len))
        return reply_error(out, cap, tag, "not found", out_len);
    size_t data_len = 0;
    if (offset < value_len) {
        uint64_t available = value_len - offset;
        data_len = count < available ? count : (size_t)available;
    }
    if (cap < 11)
        return false;
    if (data_len > cap - 11)
        data_len = cap - 11;
    size_t got = 0;
    if (data_len) {
        int result = sf_index_read(session->index, entry->path, offset,
                                   out + 11, data_len, &got);
        if (result != SF_INDEX_READ_OK)
            return reply_error(out, cap, tag,
                               result == SF_INDEX_READ_MISSING ? "not found"
                                                               : "read failed",
                               out_len);
    }
    size_t pos = 0;
    if (!reply_start(out, cap, SF_P9_RREAD, tag, &pos) ||
        !put32(out, cap, &pos, (uint32_t)got))
        return false;
    pos += got;
    return reply_done(out, &pos, out_len);
}

static bool handle_write(SfP9Session *session, Reader *r, uint8_t *out,
                         size_t cap, uint16_t tag, size_t *out_len)
{
    uint32_t fid = read32(r);
    uint64_t offset = read64(r);
    uint32_t count = read32(r);
    if (!r->ok || r->len - r->pos < count)
        return reply_error(out, cap, tag, "bad write", out_len);
    const uint8_t *data = r->data + r->pos;
    SfP9Fid *entry = fid_find(session, fid);
    if (!entry || !entry->open)
        return reply_error(out, cap, tag, "bad fid", out_len);
    if (!fid_current(session, entry))
        return reply_error(out, cap, tag, "Stale file handle", out_len);
    if (entry->is_dir || entry->mode == 0)
        return reply_error(out, cap, tag, "bad write target", out_len);
    if (entry->path_len + 1 > SF_WAL_KEY_MAX ||
        offset > SF_FILE_MAX || count > SF_FILE_MAX - offset)
        return reply_error(out, cap, tag, "too large", out_len);
    if (count) {
        if (!sf_index_stage_write(session->index, session->wal, entry->path,
                                  offset, data, count))
            return reply_error(out, cap, tag, "write failed", out_len);
        entry->dirty = true;
    }
    size_t pos = 0;
    if (!reply_start(out, cap, SF_P9_RWRITE, tag, &pos) ||
        !put32(out, cap, &pos, count))
        return false;
    return reply_done(out, &pos, out_len);
}

static bool handle_clunk(SfP9Session *session, Reader *r, uint8_t *out,
                         size_t cap, uint16_t tag, size_t *out_len)
{
    uint32_t fid = read32(r);
    if (!r->ok)
        return reply_error(out, cap, tag, "bad clunk", out_len);
    SfP9Fid *entry = fid_find(session, fid);
    if (!entry)
        return reply_error(out, cap, tag, "bad fid", out_len);
    bool current = fid_current(session, entry);
    bool committed =
        !current || !entry->dirty ||
        sf_index_session_commit(session->index, session->wal, entry->path);
    memset(entry, 0, sizeof *entry);
    if (!committed)
        return reply_error(out, cap, tag, "commit failed", out_len);
    size_t pos = 0;
    if (!reply_start(out, cap, SF_P9_RCLUNK, tag, &pos))
        return false;
    return reply_done(out, &pos, out_len);
}

static bool handle_create(SfP9Session *session, Reader *r, uint8_t *out,
                          size_t cap, uint16_t tag, size_t *out_len)
{
    uint32_t fid = read32(r);
    const uint8_t *name = NULL;
    size_t name_len = 0;
    bool named = read_string(r, &name, &name_len);
    uint32_t perm = read32(r);
    uint8_t mode = read8(r);
    if (!named || !r->ok)
        return reply_error(out, cap, tag, "bad create", out_len);
    SfP9Fid *entry = fid_find(session, fid);
    bool parent_dir = false;
    if (!entry || entry->open || !entry->path_len)
        return reply_error(out, cap, tag, "bad fid", out_len);
    if (!fid_current(session, entry))
        return reply_error(out, cap, tag, "Stale file handle", out_len);
    if (!sf_index_exists(session->index, entry->path, &parent_dir) ||
        !parent_dir)
        return reply_error(out, cap, tag, "bad fid", out_len);
    bool dir = perm & UINT32_C(0x80000000);
    unsigned access = mode & 3u;
    if ((mode & ~(3u | SF_P9_OTRUNC)) || access > 2 || (dir && mode))
        return reply_error(out, cap, tag, "bad mode", out_len);
    if (name_len > SF_P9_NAME_MAX)
        return reply_error(out, cap, tag, "File name too long", out_len);
    char path[SF_P9_PATH_MAX];
    size_t path_len = 0;
    if (!append_component(entry->path, entry->path_len, name, name_len, path,
                          &path_len))
        return reply_error(out, cap, tag, "bad name", out_len);
    bool exists_dir = false;
    if (sf_index_exists(session->index, path, &exists_dir))
        return reply_error(out, cap, tag, "file exists", out_len);
    if (!sf_index_create(session->index, session->wal, path, dir, NULL))
        return reply_error(out, cap, tag, "create failed", out_len);
    // The fid now names the new file, opened with the requested mode.
    memcpy(entry->path, path, path_len + 1);
    entry->path_len = path_len;
    entry->generation = 0;
    (void)fid_generation(session, path, &entry->generation);
    entry->open = true;
    entry->is_dir = dir;
    entry->mode = (uint8_t)access;
    size_t pos = 0;
    if (!reply_start(out, cap, SF_P9_RCREATE, tag, &pos) ||
        !put_qid(out, cap, &pos, qid_make(path, path_len, dir)) ||
        !put32(out, cap, &pos, 0))
        return false;
    return reply_done(out, &pos, out_len);
}

static bool handle_remove(SfP9Session *session, Reader *r, uint8_t *out,
                          size_t cap, uint16_t tag, size_t *out_len)
{
    uint32_t fid = read32(r);
    if (!r->ok)
        return reply_error(out, cap, tag, "bad remove", out_len);
    SfP9Fid *entry = fid_find(session, fid);
    if (!entry)
        return reply_error(out, cap, tag, "bad fid", out_len);
    bool current = fid_current(session, entry);
    // 9P clunks the fid even when the remove fails.
    bool removed = current &&
                   sf_index_remove(session->index, session->wal, entry->path,
                                   NULL);
    memset(entry, 0, sizeof *entry);
    if (!current)
        return reply_error(out, cap, tag, "Stale file handle", out_len);
    if (!removed)
        return reply_error(out, cap, tag, "remove failed", out_len);
    size_t pos = 0;
    if (!reply_start(out, cap, SF_P9_RREMOVE, tag, &pos))
        return false;
    return reply_done(out, &pos, out_len);
}

// Unlike stat(5), an existing name is replaced (one index rename), and a
// name starting with '/' is an absolute target, so a rename may change
// directory; plain 9P2000 clients never put '/' in a name. NULL: allowed.
static const char *rename_target(SfP9Session *session, const SfP9Fid *entry,
                                 const uint8_t *name, size_t name_len,
                                 bool is_dir, char *to, size_t *to_len)
{
    if (name[0] == '/') {
        to[0] = '/';
        to[1] = 0;
        *to_len = 1;
        for (size_t pos = 1; pos <= name_len;) {
            const uint8_t *slash = memchr(name + pos, '/', name_len - pos);
            size_t n = slash ? (size_t)(slash - name) - pos : name_len - pos;
            char next[SF_P9_PATH_MAX];
            size_t next_len = 0;
            if (!append_component(to, *to_len, name + pos, n, next, &next_len))
                return "rename failed"; // empty, ".", "..", too long
            memcpy(to, next, next_len + 1);
            *to_len = next_len;
            pos += n + 1;
        }
    } else {
        const uint8_t *old_name = NULL;
        size_t old_len = 0;
        if (!name_of_path(entry->path, entry->path_len, &old_name, &old_len))
            return "bad path";
        size_t parent_len = entry->path_len - old_len - 1;
        if (!append_component(parent_len ? entry->path : "/",
                              parent_len ? parent_len : 1, name, name_len, to,
                              to_len))
            return "rename failed";
    }
    char parent[SF_P9_PATH_MAX];
    size_t parent_len = (size_t)(strrchr(to, '/') - to);
    memcpy(parent, parent_len ? to : "/", parent_len ? parent_len : 1);
    parent[parent_len ? parent_len : 1] = 0;
    bool parent_dir = false, to_dir = false, busy = false;
    if (!strcmp(to, entry->path))
        return NULL;
    if (*to_len - parent_len - 1 > SF_P9_NAME_MAX)
        return "File name too long";
    if (!sf_index_exists(session->index, parent, &parent_dir))
        return "file does not exist";
    // Strings from the Linux v9fs error table, so its mount gets the errno.
    if (!parent_dir)
        return "Not a directory";
    if (*to_len > entry->path_len && to[entry->path_len] == '/' &&
        !memcmp(to, entry->path, entry->path_len))
        return "Invalid argument"; // into itself
    if (sf_index_exists(session->index, to, &to_dir)) {
        static SfIndexEntry one[1]; // single-threaded
        size_t count = 0;
        if (to_dir != is_dir)
            return to_dir ? "Is a directory" : "Not a directory";
        if (to_dir && (!sf_index_list(session->index, to, one, 1, &count) ||
                       count))
            return "Directory not empty";
    }
    if (!sf_index_rename_ok(session->index, entry->path, to, &busy))
        return busy ? "Invalid cross-device link" : "rename failed";
    return NULL;
}

// Keeps a clunkable fid slot with no path after its file was replaced.
static void invalidate_fid(SfP9Fid *entry)
{
    uint32_t fid = entry->fid;
    memset(entry, 0, sizeof *entry);
    entry->used = true;
    entry->fid = fid;
}

// Moves the marked fids, those current on the old name, to to. Fids naming
// the displaced target die; stale ones on the old name stay stale.
static void rename_fids(SfP9Session *session, const bool *moved,
                        const char *to, size_t to_len, uint64_t new_generation)
{
    for (unsigned i = 0; i < SF_P9_MAX_FIDS; i++) {
        SfP9Fid *entry = &session->fids[i];
        if (!entry->used || !entry->path_len)
            continue;
        if (moved[i]) {
            memcpy(entry->path, to, to_len);
            entry->path[to_len] = 0;
            entry->path_len = to_len;
            entry->generation = new_generation;
            entry->dirty = false;
        } else if (entry->path_len == to_len &&
                   !memcmp(entry->path, to, to_len)) {
            invalidate_fid(entry);
        }
    }
}

// Supports rename and length changes; mode/time changes are accepted and
// ignored (semfs keeps no such metadata).
static bool handle_wstat(SfP9Session *session, Reader *r, uint8_t *out,
                         size_t cap, uint16_t tag, size_t *out_len)
{
    uint32_t fid = read32(r);
    (void)read16(r); // stat[n] byte count; fields are length-checked below
    (void)read16(r); // stat size
    uint16_t type = read16(r);
    uint32_t dev = read32(r);
    uint8_t qid_type = read8(r);
    (void)read32(r); // qid version
    uint64_t qid_path = read64(r);
    uint32_t mode = read32(r);
    uint32_t atime = read32(r);
    uint32_t mtime = read32(r);
    uint64_t length = read64(r);
    const uint8_t *name = NULL, *uid = NULL, *gid = NULL, *muid = NULL;
    size_t name_len = 0, uid_len = 0, gid_len = 0, muid_len = 0;
    if (!read_string(r, &name, &name_len) ||
        !read_string(r, &uid, &uid_len) || !read_string(r, &gid, &gid_len) ||
        !read_string(r, &muid, &muid_len))
        return reply_error(out, cap, tag, "bad wstat", out_len);
    SfP9Fid *entry = fid_find(session, fid);
    bool is_dir = false;
    if (!entry || !entry->path_len)
        return reply_error(out, cap, tag, "bad fid", out_len);
    if (!fid_current(session, entry))
        return reply_error(out, cap, tag, "Stale file handle", out_len);
    if (!sf_index_exists(session->index, entry->path, &is_dir))
        return reply_error(out, cap, tag, "bad fid", out_len);
    if (mode != UINT32_MAX &&
        !(mode & UINT32_C(0x80000000)) != !is_dir)
        return reply_error(out, cap, tag, "cannot change type", out_len);
    bool sync = type == 0xffff && dev == UINT32_MAX && qid_type == 0xff &&
                qid_path == UINT64_MAX && mode == UINT32_MAX &&
                atime == UINT32_MAX && mtime == UINT32_MAX &&
                length == UINT64_MAX && !name_len && !uid_len && !gid_len &&
                !muid_len;
    if (sync) {
        // stat(5) sync request: commit and flush the path's session.
        bool had = sf_index_session_dirty(session->index, entry->path);
        if (!sf_index_session_commit(session->index, session->wal,
                                     entry->path) ||
            (!had && !sf_wal_sync(session->wal)))
            return reply_error(out, cap, tag, "commit failed", out_len);
        entry->dirty = false;
        size_t pos = 0;
        if (!reply_start(out, cap, SF_P9_RWSTAT, tag, &pos))
            return false;
        return reply_done(out, &pos, out_len);
    }
    // wstat is all or nothing (stat(5)): check the rename before truncating.
    char to[SF_P9_PATH_MAX];
    size_t to_len = 0;
    if (name_len) {
        const char *error = rename_target(session, entry, name, name_len,
                                          is_dir, to, &to_len);
        if (error)
            return reply_error(out, cap, tag, error, out_len);
    }
    if (length != UINT64_MAX) {
        uint64_t current = 0;
        bool unchanged = !is_dir &&
                         sf_index_size(session->index, entry->path, &current) &&
                         current == length;
        if (!unchanged) {
            if (is_dir ||
                !sf_index_stage_truncate(session->index, session->wal,
                                         entry->path, length))
                return reply_error(out, cap, tag, "truncate failed", out_len);
            entry->dirty = true;
        }
    }
    if (name_len) {
        bool moved[SF_P9_MAX_FIDS];
        for (unsigned i = 0; i < SF_P9_MAX_FIDS; i++) {
            const SfP9Fid *f = &session->fids[i];
            moved[i] = f->used && !strcmp(f->path, entry->path) &&
                       fid_current(session, f);
        }
        if (!sf_index_rename(session->index, session->wal, entry->path, to,
                             NULL, NULL))
            return reply_error(out, cap, tag, "rename failed", out_len);
        // rename committed the path's session
        uint64_t new_generation = 0;
        (void)fid_generation(session, to, &new_generation);
        rename_fids(session, moved, to, to_len, new_generation);
    }
    size_t pos = 0;
    if (!reply_start(out, cap, SF_P9_RWSTAT, tag, &pos))
        return false;
    return reply_done(out, &pos, out_len);
}

static bool handle_flush(Reader *r, uint8_t *out, size_t cap, uint16_t tag,
                         size_t *out_len)
{
    (void)read16(r);
    if (!r->ok)
        return reply_error(out, cap, tag, "bad flush", out_len);
    size_t pos = 0;
    if (!reply_start(out, cap, SF_P9_RFLUSH, tag, &pos))
        return false;
    return reply_done(out, &pos, out_len);
}

bool sf_p9_handle(SfP9Session *session, const uint8_t *request,
                  size_t request_len, uint8_t *response, size_t capacity,
                  size_t *response_len)
{
    if (!session || !request || !response || !response_len ||
        request_len < 7 || capacity < 7)
        return false;
    if (capacity > session->msize)
        capacity = session->msize;
    uint32_t size = le32(request);
    if (size < 7 || size > request_len)
        return false;
    uint8_t type = request[4];
    uint16_t tag = le16(request + 5);
    Reader reader = {request + 7, size - 7, 0, true};
    switch (type) {
    case SF_P9_TVERSION:
        return handle_version(session, &reader, response, capacity, tag,
                              response_len);
    case SF_P9_TATTACH:
        return handle_attach(session, &reader, response, capacity, tag,
                             response_len);
    case SF_P9_TWALK:
        return handle_walk(session, &reader, response, capacity, tag,
                           response_len);
    case SF_P9_TOPEN:
        return handle_open(session, &reader, response, capacity, tag,
                           response_len);
    case SF_P9_TSTAT:
        return handle_stat(session, &reader, response, capacity, tag,
                           response_len);
    case SF_P9_TREAD:
        return handle_read(session, &reader, response, capacity, tag,
                           response_len);
    case SF_P9_TWRITE:
        return handle_write(session, &reader, response, capacity, tag,
                            response_len);
    case SF_P9_TCLUNK:
        return handle_clunk(session, &reader, response, capacity, tag,
                            response_len);
    case SF_P9_TCREATE:
        return handle_create(session, &reader, response, capacity, tag,
                             response_len);
    case SF_P9_TREMOVE:
        return handle_remove(session, &reader, response, capacity, tag,
                             response_len);
    case SF_P9_TWSTAT:
        return handle_wstat(session, &reader, response, capacity, tag,
                            response_len);
    case SF_P9_TFLUSH:
        return handle_flush(&reader, response, capacity, tag, response_len);
    case SF_P9_TAUTH:
        return reply_error(response, capacity, tag, "auth not supported",
                           response_len);
    default:
        return reply_error(response, capacity, tag, "unsupported",
                           response_len);
    }
}
