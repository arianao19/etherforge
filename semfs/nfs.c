#include "nfs.h"

#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include "os.h"
#else
#include <sys/statvfs.h>
#endif

// RPC (RFC 5531)
enum {
    RPC_CALL = 0,
    RPC_REPLY = 1,
    MSG_ACCEPTED = 0,
    MSG_DENIED = 1,
    ACCEPT_SUCCESS = 0,
    PROG_UNAVAIL = 1,
    PROG_MISMATCH = 2,
    PROC_UNAVAIL = 3,
    GARBAGE_ARGS = 4,
    SYSTEM_ERR = 5,
    RPC_MISMATCH = 0,
    AUTH_ERROR = 1,
    AUTH_BADCRED = 1,
    AUTH_BADVERF = 3,
    AUTH_NONE = 0,
    AUTH_SYS = 1,
    AUTH_BODY_MAX = 400,
    IPPROTO_TCP_NUM = 6
};

// NFSv3 (RFC 1813)
enum {
    NFS3_OK = 0,
    NFS3ERR_NOENT = 2,
    NFS3ERR_IO = 5,
    NFS3ERR_EXIST = 17,
    NFS3ERR_XDEV = 18,
    NFS3ERR_NOTDIR = 20,
    NFS3ERR_ISDIR = 21,
    NFS3ERR_INVAL = 22,
    NFS3ERR_FBIG = 27,
    NFS3ERR_NOSPC = 28,
    NFS3ERR_ROFS = 30,
    NFS3ERR_NAMETOOLONG = 63,
    NFS3ERR_NOTEMPTY = 66,
    NFS3ERR_STALE = 70,
    NFS3ERR_BADHANDLE = 10001,
    NFS3ERR_NOT_SYNC = 10002,
    NFS3ERR_NOTSUPP = 10004,
    NFS3ERR_TOOSMALL = 10005,
    NF3REG = 1,
    NF3DIR = 2,
    UNSTABLE = 0,
    DATA_SYNC = 1,
    FILE_SYNC = 2,
    CREATE_GUARDED = 1,
    CREATE_EXCLUSIVE = 2,
    MNT3ERR_NOENT = 2,
    MNT3ERR_NOTDIR = 20,
    MNT3ERR_NAMETOOLONG = 63
};

// Attribute bits ACCESS grants (owner = everyone: AUTH_SYS is not trusted).
enum {
    ACCESS_READ = 0x01,
    ACCESS_LOOKUP = 0x02,
    ACCESS_MODIFY = 0x04,
    ACCESS_EXTEND = 0x08,
    ACCESS_DELETE = 0x10
};

// Handle: version, FNV-1a 64 of the path, path length, then the path itself
// or, past FH_ROOM bytes, its tail (resolved by a scan of the index keys).
enum { FH_VERSION = 1, FH_HEAD = 11, FH_ROOM = SF_NFS_FH_MAX - FH_HEAD };

#define FSID UINT64_C(0x73656d6673) // "semfs"

// XDR (RFC 4506): big-endian words; opaques padded with zeros to 4 bytes.
typedef struct {
    const uint8_t *p;
    size_t len, pos;
    bool ok;
} Xin;

typedef struct {
    uint8_t *p;
    size_t cap, pos;
    bool ok;
} Xout;

static size_t pad4(size_t n)
{
    return (4 - (n & 3)) & 3;
}

static uint32_t get32(Xin *x)
{
    if (!x->ok || x->len - x->pos < 4) {
        x->ok = false;
        return 0;
    }
    const uint8_t *b = x->p + x->pos;
    x->pos += 4;
    return (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 |
           b[3];
}

static uint64_t get64(Xin *x)
{
    uint64_t high = get32(x);
    return high << 32 | get32(x);
}

static bool get_bool(Xin *x)
{
    uint32_t value = get32(x);
    if (value > 1)
        x->ok = false;
    return value == 1;
}

static const uint8_t *get_fixed(Xin *x, size_t n)
{
    if (!x->ok || x->len - x->pos < n || x->len - x->pos - n < pad4(n)) {
        x->ok = false;
        return NULL;
    }
    const uint8_t *data = x->p + x->pos;
    x->pos += n + pad4(n);
    return data;
}

static const uint8_t *get_opaque(Xin *x, size_t max, size_t *len)
{
    uint32_t n = get32(x);
    *len = 0;
    if (!x->ok || n > max) {
        x->ok = false;
        return NULL;
    }
    const uint8_t *data = get_fixed(x, n);
    if (data)
        *len = n;
    return data;
}

static bool args_done(const Xin *x)
{
    return x->ok && x->pos == x->len;
}

static void put32(Xout *o, uint32_t value)
{
    if (!o->ok || o->cap - o->pos < 4) {
        o->ok = false;
        return;
    }
    uint8_t *b = o->p + o->pos;
    b[0] = (uint8_t)(value >> 24);
    b[1] = (uint8_t)(value >> 16);
    b[2] = (uint8_t)(value >> 8);
    b[3] = (uint8_t)value;
    o->pos += 4;
}

static void put64(Xout *o, uint64_t value)
{
    put32(o, (uint32_t)(value >> 32));
    put32(o, (uint32_t)value);
}

static void put_fixed(Xout *o, const void *data, size_t n)
{
    if (!o->ok || o->cap - o->pos < n || o->cap - o->pos - n < pad4(n)) {
        o->ok = false;
        return;
    }
    if (n)
        memcpy(o->p + o->pos, data, n);
    memset(o->p + o->pos + n, 0, pad4(n));
    o->pos += n + pad4(n);
}

static void put_opaque(Xout *o, const void *data, size_t n)
{
    put32(o, (uint32_t)n);
    put_fixed(o, data, n);
}

static uint64_t fnv64(const void *data, size_t len)
{
    const uint8_t *bytes = data;
    uint64_t hash = UINT64_C(1469598103934665603);
    for (size_t i = 0; i < len; i++) {
        hash ^= bytes[i];
        hash *= UINT64_C(1099511628211);
    }
    return hash;
}

// Paths, handles, attributes

typedef struct {
    uint8_t bytes[SF_NFS_FH_MAX];
    size_t len;
} Fh;

typedef struct {
    char path[SF_NFS_PATH_MAX];
    size_t len;
    bool is_dir;
} Obj;

typedef struct {
    bool is_dir;
    uint64_t size, time_sec, fileid;
} Attr;

static void be64(uint8_t *p, uint64_t value)
{
    for (int i = 7; i >= 0; i--, value >>= 8)
        p[i] = (uint8_t)value;
}

static uint64_t from_be64(const uint8_t *p)
{
    uint64_t value = 0;
    for (int i = 0; i < 8; i++)
        value = value << 8 | p[i];
    return value;
}

static void fh_make(const char *path, size_t len, Fh *fh)
{
    size_t kept = len < FH_ROOM ? len : FH_ROOM;
    fh->bytes[0] = FH_VERSION;
    be64(fh->bytes + 1, fnv64(path, len));
    fh->bytes[9] = (uint8_t)(len >> 8);
    fh->bytes[10] = (uint8_t)len;
    memcpy(fh->bytes + FH_HEAD, path + len - kept, kept);
    fh->len = FH_HEAD + kept;
}

// Long path from its handle: the one live path (or directory prefix) of that
// length, hash and tail. Two distinct matches fail closed as stale.
static bool fh_find_long(const SfIndex *index, uint64_t hash, size_t len,
                         const uint8_t *tail, char *out)
{
    bool found = false;
    for (uint32_t i = 0; i < index->entry_count; i++) {
        const SfIndexSlot *slot = &index->slots[i];
        const uint8_t *key = index->keys + slot->key_off;
        if (!slot->live || slot->key_len < 2 || (key[0] != 'p' && key[0] != 'd'))
            continue;
        const uint8_t *path = key + 1;
        size_t path_len = slot->key_len - 1;
        if (path_len < len || (path_len > len && path[len] != '/') ||
            memcmp(path + len - FH_ROOM, tail, FH_ROOM) ||
            fnv64(path, len) != hash)
            continue;
        if (found && memcmp(out, path, len))
            return false;
        memcpy(out, path, len);
        found = true;
    }
    if (found)
        out[len] = 0;
    return found;
}

static uint32_t fh_resolve(const SfNfs *nfs, const uint8_t *fh, size_t fh_len,
                           Obj *obj)
{
    if (fh_len < FH_HEAD || fh[0] != FH_VERSION)
        return NFS3ERR_BADHANDLE;
    uint64_t hash = from_be64(fh + 1);
    size_t len = (size_t)fh[9] << 8 | fh[10];
    if (!len || len >= SF_NFS_PATH_MAX ||
        fh_len - FH_HEAD != (len < FH_ROOM ? len : FH_ROOM))
        return NFS3ERR_BADHANDLE;
    if (len <= FH_ROOM) {
        memcpy(obj->path, fh + FH_HEAD, len);
        obj->path[len] = 0;
        // A NUL inside would make the C string name a different path.
        if (memchr(obj->path, 0, len) || fnv64(obj->path, len) != hash)
            return NFS3ERR_BADHANDLE;
    } else if (!fh_find_long(nfs->index, hash, len, fh + FH_HEAD, obj->path)) {
        return NFS3ERR_STALE;
    }
    obj->len = len;
    if (!sf_index_exists(nfs->index, obj->path, &obj->is_dir))
        return NFS3ERR_STALE;
    return NFS3_OK;
}

static bool attr_get(const SfNfs *nfs, const char *path, Attr *attr)
{
    bool is_dir = false;
    if (!sf_index_exists(nfs->index, path, &is_dir))
        return false;
    attr->is_dir = is_dir;
    attr->size = 0;
    if (!is_dir)
        (void)sf_index_size(nfs->index, path, &attr->size);
    uint64_t stamp = sf_index_stamp(nfs->index, path);
    if (is_dir) {
        attr->time_sec = (uint32_t)stamp;
    } else {
        uint64_t mtime = sf_index_mtime(nfs->index, path);
        attr->time_sec = mtime ? mtime : (uint32_t)stamp;
    }
    attr->fileid = fnv64(path, strlen(path));
    return true;
}

// The version stores mtime (Unix seconds) and it is used for NFS times; a
// legacy v2 value has none and falls back to the change stamp. Directories
// have no version and use the change stamp; whole seconds, as OpenBSD's
// client compares them.
static uint64_t nfs_time(uint64_t seconds)
{
    return seconds << 32;
}

static void put_time(Xout *o, uint64_t seconds)
{
    put64(o, nfs_time(seconds));
}

static void put_fattr(Xout *o, const SfNfs *nfs, const Attr *a)
{
    put32(o, a->is_dir ? NF3DIR : NF3REG);
    put32(o, a->is_dir ? 0755 : 0644);
    put32(o, a->is_dir ? 2 : 1);
    put32(o, nfs->uid);
    put32(o, nfs->gid);
    put64(o, a->size);
    put64(o, a->size);
    put64(o, 0); // rdev
    put64(o, FSID);
    put64(o, a->fileid);
    put_time(o, a->time_sec); // atime
    put_time(o, a->time_sec); // mtime
    put_time(o, a->time_sec); // ctime
}

static void put_post_attr(Xout *o, const SfNfs *nfs, const char *path)
{
    Attr attr;
    bool have = path && attr_get(nfs, path, &attr);
    put32(o, have);
    if (have)
        put_fattr(o, nfs, &attr);
}

// wcc_data: attributes before (pre may be NULL) and after the operation.
static void put_wcc(Xout *o, const SfNfs *nfs, const Attr *pre,
                    const char *path)
{
    put32(o, pre != NULL);
    if (pre) {
        put64(o, pre->size);
        put_time(o, pre->time_sec);
        put_time(o, pre->time_sec);
    }
    put_post_attr(o, nfs, path);
}

static void put_fh(Xout *o, const char *path, size_t len)
{
    Fh fh;
    fh_make(path, len, &fh);
    put_opaque(o, fh.bytes, fh.len);
}

static bool is_dot(const uint8_t *name, size_t len)
{
    return (len == 1 && name[0] == '.') ||
           (len == 2 && name[0] == '.' && name[1] == '.');
}

static bool join_path(const Obj *dir, const uint8_t *name, size_t len,
                      Obj *out)
{
    size_t sep = dir->len == 1 ? 0 : 1;
    if (dir->len + sep + len >= SF_NFS_PATH_MAX)
        return false;
    memcpy(out->path, dir->path, dir->len);
    if (sep)
        out->path[dir->len] = '/';
    memcpy(out->path + dir->len + sep, name, len);
    out->len = dir->len + sep + len;
    out->path[out->len] = 0;
    out->is_dir = false;
    return true;
}

static uint32_t child_path(const Obj *dir, const uint8_t *name, size_t len,
                           Obj *out)
{
    if (len > SF_NFS_NAME_MAX)
        return NFS3ERR_NAMETOOLONG;
    if (!len || is_dot(name, len) || memchr(name, '/', len) ||
        memchr(name, 0, len))
        return NFS3ERR_INVAL;
    return join_path(dir, name, len, out) ? NFS3_OK : NFS3ERR_NAMETOOLONG;
}

static void parent_path(const Obj *obj, Obj *out)
{
    size_t len = obj->len;
    while (len > 1 && obj->path[len - 1] != '/')
        len--;
    if (len > 1)
        len--; // drop the slash, keep "/" for the root
    memcpy(out->path, obj->path, len);
    out->path[len] = 0;
    out->len = len;
    out->is_dir = true;
}

// Why an index write failed: frozen node, full index, or I/O.
static uint32_t write_error(const SfNfs *nfs, const char *path,
                            size_t value_len)
{
    if (nfs->index->frozen)
        return NFS3ERR_ROFS;
    uint8_t key[SF_WAL_KEY_MAX];
    size_t len = strlen(path);
    key[0] = 'p';
    memcpy(key + 1, path, len);
    if (!sf_index_can_apply(nfs->index, SF_WAL_PUT, key, len + 1, value_len))
        return NFS3ERR_NOSPC;
    return NFS3ERR_IO;
}

static bool dir_empty(const SfNfs *nfs, const char *path)
{
    SfIndexEntry one[1];
    size_t count = 0;
    return sf_index_list(nfs->index, path, one, 1, &count) && !count;
}

typedef struct {
    bool set_size;
    uint64_t size;
} Sattr;

// sattr3: mode, uid, gid and times are accepted and not stored (as FUSE).
static void get_sattr(Xin *x, Sattr *s)
{
    for (int i = 0; i < 3; i++)
        if (get_bool(x))
            (void)get32(x);
    s->set_size = get_bool(x);
    s->size = s->set_size ? get64(x) : 0;
    for (int i = 0; i < 2; i++) {
        uint32_t how = get32(x);
        if (how > 2)
            x->ok = false;
        else if (how == 2)
            (void)get64(x);
    }
}

// Every procedure decodes all its arguments first: a malformed call changes
// nothing and gets GARBAGE_ARGS.
typedef struct {
    SfNfs *nfs;
    Xin *x;
    Xout *o;
} Call;

static uint32_t take_fh(Call *c, Obj *obj, bool *garbage)
{
    size_t len = 0;
    const uint8_t *fh = get_opaque(c->x, SF_NFS_FH_MAX, &len);
    if (!fh) {
        *garbage = true;
        return 0;
    }
    return fh_resolve(c->nfs, fh, len, obj);
}

static int nfs_getattr(Call *c)
{
    Obj obj;
    bool garbage = false;
    uint32_t status = take_fh(c, &obj, &garbage);
    if (garbage || !args_done(c->x))
        return GARBAGE_ARGS;
    Attr attr;
    if (!status && !attr_get(c->nfs, obj.path, &attr))
        status = NFS3ERR_STALE;
    put32(c->o, status);
    if (!status)
        put_fattr(c->o, c->nfs, &attr);
    return ACCEPT_SUCCESS;
}

static int nfs_setattr(Call *c)
{
    Obj obj;
    bool garbage = false;
    uint32_t status = take_fh(c, &obj, &garbage);
    Sattr sattr;
    get_sattr(c->x, &sattr);
    bool guard = get_bool(c->x);
    uint64_t guard_time = guard ? get64(c->x) : 0;
    if (garbage || !args_done(c->x))
        return GARBAGE_ARGS;
    if (status) {
        put32(c->o, status);
        put_wcc(c->o, c->nfs, NULL, NULL);
        return ACCEPT_SUCCESS;
    }
    Attr pre;
    attr_get(c->nfs, obj.path, &pre);
    if (guard && guard_time != nfs_time(pre.time_sec))
        status = NFS3ERR_NOT_SYNC;
    else if (sattr.set_size && pre.is_dir)
        status = NFS3ERR_INVAL;
    else if (sattr.set_size && sattr.size > SF_FILE_MAX)
        status = NFS3ERR_FBIG;
    else if (sattr.set_size &&
             !sf_index_truncate(c->nfs->index, c->nfs->wal, obj.path,
                                sattr.size, NULL))
        status = write_error(c->nfs, obj.path, 0);
    put32(c->o, status);
    put_wcc(c->o, c->nfs, &pre, obj.path);
    return ACCEPT_SUCCESS;
}

static int nfs_lookup(Call *c)
{
    Obj dir, obj;
    bool garbage = false;
    uint32_t status = take_fh(c, &dir, &garbage);
    size_t name_len = 0;
    const uint8_t *name = get_opaque(c->x, SF_NFS_MAX_CALL, &name_len);
    if (garbage || !name || !args_done(c->x))
        return GARBAGE_ARGS;
    if (status) {
        put32(c->o, status);
        put32(c->o, 0);
        return ACCEPT_SUCCESS;
    }
    if (!dir.is_dir) {
        status = NFS3ERR_NOTDIR;
    } else if (name_len == 1 && name[0] == '.') {
        obj = dir;
    } else if (name_len == 2 && name[0] == '.' && name[1] == '.') {
        parent_path(&dir, &obj);
    } else {
        status = child_path(&dir, name, name_len, &obj);
        if (status == NFS3ERR_INVAL)
            status = NFS3ERR_NOENT;
        if (!status && !sf_index_exists(c->nfs->index, obj.path, &obj.is_dir))
            status = NFS3ERR_NOENT;
    }
    put32(c->o, status);
    if (!status) {
        put_fh(c->o, obj.path, obj.len);
        put_post_attr(c->o, c->nfs, obj.path);
    }
    put_post_attr(c->o, c->nfs, dir.path);
    return ACCEPT_SUCCESS;
}

static int nfs_access(Call *c)
{
    Obj obj;
    bool garbage = false;
    uint32_t status = take_fh(c, &obj, &garbage);
    uint32_t want = get32(c->x);
    if (garbage || !args_done(c->x))
        return GARBAGE_ARGS;
    put32(c->o, status);
    if (status) {
        put32(c->o, 0);
        return ACCEPT_SUCCESS;
    }
    uint32_t allowed = obj.is_dir ? ACCESS_READ | ACCESS_LOOKUP |
                                        ACCESS_MODIFY | ACCESS_EXTEND |
                                        ACCESS_DELETE
                                  : ACCESS_READ | ACCESS_MODIFY | ACCESS_EXTEND;
    put_post_attr(c->o, c->nfs, obj.path);
    put32(c->o, want & allowed);
    return ACCEPT_SUCCESS;
}

static int nfs_read(Call *c)
{
    Obj obj;
    bool garbage = false;
    uint32_t status = take_fh(c, &obj, &garbage);
    uint64_t offset = get64(c->x);
    uint32_t count = get32(c->x);
    if (garbage || !args_done(c->x))
        return GARBAGE_ARGS;
    if (!status && obj.is_dir)
        status = NFS3ERR_ISDIR;
    static uint8_t io_buf[SF_NFS_IO_MAX]; // single-threaded server
    uint64_t size = 0;
    size_t len = 0, got = 0;
    if (!status) {
        if (!sf_index_size(c->nfs->index, obj.path, &size))
            size = 0;
        if (offset < size) {
            uint64_t available = size - offset;
            len = available < count ? (size_t)available : count;
        }
        if (len > SF_NFS_IO_MAX)
            len = SF_NFS_IO_MAX;
        // status, post_op_attr, count, eof, data length and padding fit.
        size_t room = c->o->cap - c->o->pos;
        room = room > 112 ? (room - 112) & ~(size_t)3 : 0;
        if (len > room)
            len = room;
        if (len) {
            int r = sf_index_read(c->nfs->index, obj.path, offset, io_buf, len,
                                  &got);
            if (r == SF_INDEX_READ_IO)
                status = NFS3ERR_IO;
            else if (r == SF_INDEX_READ_MISSING)
                status = NFS3ERR_STALE;
            len = got;
        }
    }
    put32(c->o, status);
    put_post_attr(c->o, c->nfs, status == NFS3ERR_ISDIR || !status ? obj.path
                                                                   : NULL);
    if (status)
        return ACCEPT_SUCCESS;
    put32(c->o, (uint32_t)len);
    put32(c->o, offset + len >= size);
    put_opaque(c->o, len ? io_buf : NULL, len);
    return ACCEPT_SUCCESS;
}

static int nfs_write(Call *c)
{
    Obj obj;
    bool garbage = false;
    uint32_t status = take_fh(c, &obj, &garbage);
    uint64_t offset = get64(c->x);
    uint32_t count = get32(c->x);
    uint32_t stable = get32(c->x);
    size_t len = 0;
    const uint8_t *data = get_opaque(c->x, SF_NFS_IO_MAX, &len);
    if (garbage || !data || stable > FILE_SYNC || count != len ||
        !args_done(c->x))
        return GARBAGE_ARGS;
    if (status) {
        put32(c->o, status);
        put_wcc(c->o, c->nfs, NULL, NULL);
        return ACCEPT_SUCCESS;
    }
    Attr pre;
    attr_get(c->nfs, obj.path, &pre);
    if (obj.is_dir)
        status = NFS3ERR_ISDIR;
    else if (offset > SF_FILE_MAX || len > SF_FILE_MAX - offset)
        status = NFS3ERR_FBIG;
    // UNSTABLE stages in the path's session and is made durable by COMMIT.
    // DATA_SYNC and FILE_SYNC commit and flush before replying.
    else if (len) {
        if (stable == UNSTABLE) {
            if (!sf_index_stage_write(c->nfs->index, c->nfs->wal, obj.path,
                                      offset, data, len))
                status = write_error(c->nfs, obj.path, 0);
        } else if (!sf_index_stage_write(c->nfs->index, c->nfs->wal, obj.path,
                                         offset, data, len) ||
                   !sf_index_session_commit(c->nfs->index, c->nfs->wal,
                                            obj.path)) {
            status = write_error(c->nfs, obj.path, 0);
        }
    }
    put32(c->o, status);
    put_wcc(c->o, c->nfs, &pre, obj.path);
    if (status)
        return ACCEPT_SUCCESS;
    put32(c->o, count);
    put32(c->o, stable == UNSTABLE ? UNSTABLE : FILE_SYNC);
    put64(c->o, c->nfs->write_verf);
    return ACCEPT_SUCCESS;
}

static bool excl_match(const SfNfs *nfs, const char *path,
                       const uint8_t *verf)
{
    for (unsigned i = 0; i < SF_NFS_EXCL_SLOTS; i++)
        if (nfs->excl[i].used && !strcmp(nfs->excl[i].path, path) &&
            !memcmp(nfs->excl[i].verf, verf, 8))
            return true;
    return false;
}

static void excl_remember(SfNfs *nfs, const Obj *obj, const uint8_t *verf)
{
    SfNfsExcl *slot = &nfs->excl[nfs->excl_next];
    nfs->excl_next = (nfs->excl_next + 1) % SF_NFS_EXCL_SLOTS;
    memcpy(slot->path, obj->path, obj->len + 1);
    memcpy(slot->verf, verf, 8);
    slot->used = true;
}

// CREATE and MKDIR share argument checks and reply shape.
static int make_node(Call *c, bool mkdir)
{
    Obj dir, obj;
    bool garbage = false;
    uint32_t status = take_fh(c, &dir, &garbage);
    size_t name_len = 0;
    const uint8_t *name = get_opaque(c->x, SF_NFS_MAX_CALL, &name_len);
    uint32_t how = mkdir ? 0 : get32(c->x);
    Sattr sattr = {false, 0};
    const uint8_t *verf = NULL;
    if (how == CREATE_EXCLUSIVE)
        verf = get_fixed(c->x, 8);
    else if (how < CREATE_EXCLUSIVE)
        get_sattr(c->x, &sattr);
    if (garbage || !name || how > CREATE_EXCLUSIVE ||
        (how == CREATE_EXCLUSIVE && !verf) || !args_done(c->x))
        return GARBAGE_ARGS;
    if (status) {
        put32(c->o, status);
        put_wcc(c->o, c->nfs, NULL, NULL);
        return ACCEPT_SUCCESS;
    }
    Attr pre;
    attr_get(c->nfs, dir.path, &pre);
    bool exists = false;
    if (!dir.is_dir)
        status = NFS3ERR_NOTDIR;
    else if (is_dot(name, name_len))
        status = NFS3ERR_EXIST;
    else
        status = child_path(&dir, name, name_len, &obj);
    if (!status)
        exists = sf_index_exists(c->nfs->index, obj.path, &obj.is_dir);
    if (status) {
    } else if (mkdir) {
        if (exists)
            status = NFS3ERR_EXIST;
        else if (!sf_index_create(c->nfs->index, c->nfs->wal, obj.path, true,
                                  NULL))
            status = write_error(c->nfs, obj.path, 0);
    } else if (exists) {
        // UNCHECKED opens an existing file; EXCLUSIVE accepts its own replay.
        if (obj.is_dir || how == CREATE_GUARDED ||
            (how == CREATE_EXCLUSIVE && !excl_match(c->nfs, obj.path, verf)))
            status = NFS3ERR_EXIST;
    } else if (!sf_index_create(c->nfs->index, c->nfs->wal, obj.path, false,
                                NULL)) {
        status = write_error(c->nfs, obj.path, 0);
    } else if (how == CREATE_EXCLUSIVE) {
        excl_remember(c->nfs, &obj, verf);
    }
    if (!status && sattr.set_size) {
        if (sattr.size > SF_FILE_MAX)
            status = NFS3ERR_FBIG;
        else if (!sf_index_truncate(c->nfs->index, c->nfs->wal, obj.path,
                                    sattr.size, NULL))
            status = write_error(c->nfs, obj.path, 0);
    }
    put32(c->o, status);
    if (!status) {
        put32(c->o, 1);
        put_fh(c->o, obj.path, obj.len);
        put_post_attr(c->o, c->nfs, obj.path);
    }
    put_wcc(c->o, c->nfs, &pre, dir.path);
    return ACCEPT_SUCCESS;
}

static int nfs_create(Call *c)
{
    return make_node(c, false);
}

static int nfs_mkdir(Call *c)
{
    return make_node(c, true);
}

// REMOVE and RMDIR.
static int unlink_node(Call *c, bool rmdir)
{
    Obj dir, obj;
    bool garbage = false;
    uint32_t status = take_fh(c, &dir, &garbage);
    size_t name_len = 0;
    const uint8_t *name = get_opaque(c->x, SF_NFS_MAX_CALL, &name_len);
    if (garbage || !name || !args_done(c->x))
        return GARBAGE_ARGS;
    if (status) {
        put32(c->o, status);
        put_wcc(c->o, c->nfs, NULL, NULL);
        return ACCEPT_SUCCESS;
    }
    Attr pre;
    attr_get(c->nfs, dir.path, &pre);
    if (!dir.is_dir)
        status = NFS3ERR_NOTDIR;
    else
        status = child_path(&dir, name, name_len, &obj);
    if (status) {
    } else if (!sf_index_exists(c->nfs->index, obj.path, &obj.is_dir)) {
        status = NFS3ERR_NOENT;
    } else if (rmdir && !obj.is_dir) {
        status = NFS3ERR_NOTDIR;
    } else if (!rmdir && obj.is_dir) {
        status = NFS3ERR_ISDIR;
    } else if (rmdir && !dir_empty(c->nfs, obj.path)) {
        status = NFS3ERR_NOTEMPTY;
    } else if (!sf_index_remove(c->nfs->index, c->nfs->wal, obj.path, NULL)) {
        status = write_error(c->nfs, obj.path, 0);
    }
    put32(c->o, status);
    put_wcc(c->o, c->nfs, &pre, dir.path);
    return ACCEPT_SUCCESS;
}

static int nfs_remove(Call *c)
{
    return unlink_node(c, false);
}

static int nfs_rmdir(Call *c)
{
    return unlink_node(c, true);
}

static int nfs_rename(Call *c)
{
    Obj from_dir, to_dir, from, to;
    bool garbage = false;
    uint32_t from_status = take_fh(c, &from_dir, &garbage);
    size_t from_len = 0, to_len = 0;
    const uint8_t *from_name = get_opaque(c->x, SF_NFS_MAX_CALL, &from_len);
    uint32_t to_status = take_fh(c, &to_dir, &garbage);
    const uint8_t *to_name = get_opaque(c->x, SF_NFS_MAX_CALL, &to_len);
    if (garbage || !from_name || !to_name || !args_done(c->x))
        return GARBAGE_ARGS;
    uint32_t status = from_status ? from_status : to_status;
    if (status) {
        put32(c->o, status);
        put_wcc(c->o, c->nfs, NULL, NULL);
        put_wcc(c->o, c->nfs, NULL, NULL);
        return ACCEPT_SUCCESS;
    }
    Attr from_pre, to_pre;
    attr_get(c->nfs, from_dir.path, &from_pre);
    attr_get(c->nfs, to_dir.path, &to_pre);
    bool to_exists = false;
    if (!from_dir.is_dir || !to_dir.is_dir)
        status = NFS3ERR_NOTDIR;
    else if ((status = child_path(&from_dir, from_name, from_len, &from)) ||
             (status = child_path(&to_dir, to_name, to_len, &to))) {
    } else if (!sf_index_exists(c->nfs->index, from.path, &from.is_dir)) {
        status = NFS3ERR_NOENT;
    } else if (from.len == to.len && !memcmp(from.path, to.path, to.len)) {
        // rename(2) onto itself does nothing.
    } else if (to.len > from.len && !memcmp(to.path, from.path, from.len) &&
               to.path[from.len] == '/') {
        status = NFS3ERR_INVAL;
    } else if ((to_exists =
                    sf_index_exists(c->nfs->index, to.path, &to.is_dir)) &&
               to.is_dir != from.is_dir) {
        status = from.is_dir ? NFS3ERR_NOTDIR : NFS3ERR_ISDIR;
    } else if (to_exists && to.is_dir && !dir_empty(c->nfs, to.path)) {
        status = NFS3ERR_NOTEMPTY;
    } else if (from.is_dir && !dir_empty(c->nfs, from.path)) {
        // The index moves files and empty directories only; XDEV makes mv
        // fall back to copy and delete.
        status = NFS3ERR_XDEV;
    } else if (!sf_index_rename(c->nfs->index, c->nfs->wal, from.path, to.path,
                                NULL, NULL)) {
        status = write_error(c->nfs, to.path, 0);
    }
    put32(c->o, status);
    put_wcc(c->o, c->nfs, &from_pre, from_dir.path);
    put_wcc(c->o, c->nfs, &to_pre, to_dir.path);
    return ACCEPT_SUCCESS;
}

// READDIR cookies are a 63-bit hash of the entry name and the listing is
// sorted by it, so a cookie names a place that does not move when other
// entries come and go: no entry is skipped or repeated across calls unless
// it was itself added or removed. "." and ".." take cookies 1 and 2.
static uint64_t name_cookie(const uint8_t *name, size_t len)
{
    uint64_t cookie = fnv64(name, len) >> 1;
    return cookie < 3 ? cookie + 3 : cookie;
}

static int by_cookie_entry(const void *a, const void *b)
{
    const SfIndexEntry *x = a, *y = b;
    uint64_t cx = name_cookie(x->name, x->name_len);
    uint64_t cy = name_cookie(y->name, y->name_len);
    if (cx != cy)
        return cx < cy ? -1 : 1;
    size_t common = x->name_len < y->name_len ? x->name_len : y->name_len;
    int order = memcmp(x->name, y->name, common);
    if (order)
        return order;
    return (x->name_len > y->name_len) - (x->name_len < y->name_len);
}

static void dir_slot_at(const SfIndexEntry *entries, size_t k,
                        uint64_t *cookie, const uint8_t **name,
                        size_t *name_len)
{
    if (k == 0) {
        *cookie = 1;
        *name = (const uint8_t *)".";
        *name_len = 1;
    } else if (k == 1) {
        *cookie = 2;
        *name = (const uint8_t *)"..";
        *name_len = 2;
    } else {
        const SfIndexEntry *entry = &entries[k - 2];
        *cookie = name_cookie(entry->name, entry->name_len);
        *name = entry->name;
        *name_len = entry->name_len;
    }
}

static int read_dir(Call *c, bool plus)
{
    Obj dir;
    bool garbage = false;
    uint32_t status = take_fh(c, &dir, &garbage);
    uint64_t cookie = get64(c->x);
    (void)get_fixed(c->x, 8); // cookieverf: cookies never go stale here
    if (plus)
        (void)get32(c->x); // dircount: maxcount bounds the reply
    uint32_t count = get32(c->x);
    if (garbage || !args_done(c->x))
        return GARBAGE_ARGS;
    Xout *o = c->o;
    size_t start = o->pos;
    size_t entry_count = 0;
    if (!status && !dir.is_dir)
        status = NFS3ERR_NOTDIR;
    if (!status &&
        !sf_index_list_scratch(c->nfs->index, dir.path, &entry_count))
        status = NFS3ERR_IO;
    put32(o, status);
    put_post_attr(o, c->nfs, status == NFS3ERR_NOTDIR || !status ? dir.path
                                                                 : NULL);
    if (status)
        return ACCEPT_SUCCESS;
    SfIndexEntry *entries = c->nfs->index->list;
    qsort(entries, entry_count, sizeof *entries, by_cookie_entry);
    size_t total = entry_count + 2;
    size_t k = 0;
    // Find the first cookie after the request's.
    while (k < total) {
        uint64_t ck;
        const uint8_t *nm;
        size_t nl;
        dir_slot_at(entries, k, &ck, &nm, &nl);
        (void)nm;
        (void)nl;
        if (ck > cookie)
            break;
        k++;
    }
    put64(o, 0); // cookieverf
    // count bounds the READDIR3resok/READDIRPLUS3resok (RFC 1813).
    size_t limit = start + 4 + (size_t)count;
    if (limit > o->cap || limit < start)
        limit = o->cap;
    size_t first = k, group_pos = o->pos, group_k = k;
    uint64_t prev_cookie = 0;
    while (k < total && o->ok) {
        uint64_t slot_cookie;
        const uint8_t *slot_name;
        size_t slot_name_len;
        dir_slot_at(entries, k, &slot_cookie, &slot_name, &slot_name_len);
        Obj child;
        if (k == 0)
            child = dir;
        else if (k == 1)
            parent_path(&dir, &child);
        else if (!join_path(&dir, slot_name, slot_name_len, &child))
            return SYSTEM_ERR; // index paths are shorter than this limit
        if (k == first || slot_cookie != prev_cookie) {
            group_pos = o->pos;
            group_k = k;
        }
        size_t before = o->pos;
        Xout trial = {o->p, limit >= 8 ? limit - 8 : 0, o->pos, true};
        if (trial.cap < trial.pos)
            trial.ok = false;
        put32(&trial, 1);
        put64(&trial, fnv64(child.path, child.len));
        put_opaque(&trial, slot_name, slot_name_len);
        put64(&trial, slot_cookie);
        if (plus) {
            put_post_attr(&trial, c->nfs, child.path);
            put32(&trial, 1);
            put_fh(&trial, child.path, child.len);
        }
        if (!trial.ok) {
            // Never split equal cookies across replies: the resumed call
            // would skip the rest of the group.
            if (group_k != k) {
                o->pos = group_pos;
                k = group_k;
            } else {
                o->pos = before;
            }
            break;
        }
        o->pos = trial.pos;
        prev_cookie = slot_cookie;
        k++;
    }
    if (k == first && k < total) {
        o->pos = start;
        put32(o, NFS3ERR_TOOSMALL);
        put_post_attr(o, c->nfs, dir.path);
        return ACCEPT_SUCCESS;
    }
    put32(o, 0);
    put32(o, k == total);
    return ACCEPT_SUCCESS;
}

static int nfs_readdir(Call *c)
{
    return read_dir(c, false);
}

static int nfs_readdirplus(Call *c)
{
    return read_dir(c, true);
}

typedef struct {
    uint64_t bsize, blocks, bfree, files, ffree;
} DiskStat;

static uint64_t mul_cap(uint64_t a, uint64_t b)
{
    if (a && b > UINT64_MAX / a)
        return UINT64_MAX;
    return a * b;
}

static bool disk_stat(const char *path, DiskStat *out)
{
#ifdef _WIN32
    ULARGE_INTEGER avail, total, free_bytes;
    const char *p = path && *path ? path : ".";
    if (!GetDiskFreeSpaceExA(p, &avail, &total, &free_bytes) &&
        !GetDiskFreeSpaceExA(".", &avail, &total, &free_bytes))
        return false;
    out->bsize = 1;
    out->blocks = total.QuadPart;
    out->bfree = free_bytes.QuadPart;
    out->files = total.QuadPart / 4096 + 1;
    out->ffree = free_bytes.QuadPart / 4096;
#else
    struct statvfs vfs;
    if (!path || statvfs(path, &vfs) != 0)
        return false;
    out->bsize = vfs.f_bsize;
    out->blocks = vfs.f_blocks;
    out->bfree = vfs.f_bfree;
    out->files = vfs.f_files;
    out->ffree = vfs.f_ffree;
#endif
    return true;
}

static int nfs_fsstat(Call *c)
{
    Obj obj;
    bool garbage = false;
    uint32_t status = take_fh(c, &obj, &garbage);
    if (garbage || !args_done(c->x))
        return GARBAGE_ARGS;
    DiskStat disk;
    if (!status && !disk_stat(c->nfs->path, &disk))
        status = NFS3ERR_IO;
    put32(c->o, status);
    put_post_attr(c->o, c->nfs, status ? NULL : obj.path);
    if (status)
        return ACCEPT_SUCCESS;
    uint64_t total_bytes = mul_cap(disk.bsize, disk.blocks);
    uint64_t free_bytes = mul_cap(disk.bsize, disk.bfree);
    put64(c->o, total_bytes);
    put64(c->o, free_bytes);
    put64(c->o, free_bytes);
    put64(c->o, disk.files);
    put64(c->o, disk.ffree);
    put64(c->o, disk.ffree);
    put32(c->o, 0); // invarsec
    return ACCEPT_SUCCESS;
}

static int nfs_fsinfo(Call *c)
{
    Obj obj;
    bool garbage = false;
    uint32_t status = take_fh(c, &obj, &garbage);
    if (garbage || !args_done(c->x))
        return GARBAGE_ARGS;
    put32(c->o, status);
    put_post_attr(c->o, c->nfs, status ? NULL : obj.path);
    if (status)
        return ACCEPT_SUCCESS;
    put32(c->o, SF_NFS_IO_MAX); // rtmax
    put32(c->o, SF_NFS_IO_MAX); // rtpref
    put32(c->o, 4096);          // rtmult
    put32(c->o, SF_NFS_IO_MAX); // wtmax
    put32(c->o, SF_NFS_IO_MAX); // wtpref
    put32(c->o, 4096);          // wtmult
    put32(c->o, 32768);         // dtpref
    put64(c->o, SF_FILE_MAX); // maxfilesize; WRITE/setattr enforce it
    put32(c->o, 1);             // time_delta: 1 s
    put32(c->o, 0);
    put32(c->o, 0x08);          // FSF3_HOMOGENEOUS; no links, no set time
    return ACCEPT_SUCCESS;
}

static int nfs_pathconf(Call *c)
{
    Obj obj;
    bool garbage = false;
    uint32_t status = take_fh(c, &obj, &garbage);
    if (garbage || !args_done(c->x))
        return GARBAGE_ARGS;
    put32(c->o, status);
    put_post_attr(c->o, c->nfs, status ? NULL : obj.path);
    if (status)
        return ACCEPT_SUCCESS;
    put32(c->o, 1);              // linkmax
    put32(c->o, SF_NFS_NAME_MAX);
    put32(c->o, 1);              // no_trunc
    put32(c->o, 1);              // chown_restricted
    put32(c->o, 0);              // case_insensitive
    put32(c->o, 1);              // case_preserving
    return ACCEPT_SUCCESS;
}

static int nfs_commit(Call *c)
{
    Obj obj;
    bool garbage = false;
    uint32_t status = take_fh(c, &obj, &garbage);
    (void)get64(c->x);
    (void)get32(c->x);
    if (garbage || !args_done(c->x))
        return GARBAGE_ARGS;
    if (status) {
        put32(c->o, status);
        put_wcc(c->o, c->nfs, NULL, NULL);
        return ACCEPT_SUCCESS;
    }
    Attr pre;
    attr_get(c->nfs, obj.path, &pre);
    bool dirty = sf_index_session_dirty(c->nfs->index, obj.path);
    if (dirty ? !sf_index_session_commit(c->nfs->index, c->nfs->wal,
                                         obj.path)
              : !sf_wal_sync(c->nfs->wal))
        status = NFS3ERR_IO;
    put32(c->o, status);
    put_wcc(c->o, c->nfs, &pre, obj.path);
    if (!status)
        put64(c->o, c->nfs->write_verf);
    return ACCEPT_SUCCESS;
}

// READLINK, SYMLINK, MKNOD, LINK: no such objects. Arguments are not
// decoded; the failure bodies carry no attributes.
static int nfs_notsupp(Call *c, unsigned proc)
{
    put32(c->o, NFS3ERR_NOTSUPP);
    if (proc == 5 || proc == 15)
        put32(c->o, 0); // post_op_attr
    if (proc != 5) {
        put32(c->o, 0); // wcc_data
        put32(c->o, 0);
    }
    return ACCEPT_SUCCESS;
}

static int nfs_dispatch(Call *c, uint32_t proc)
{
    switch (proc) {
    case 0:
        return args_done(c->x) ? ACCEPT_SUCCESS : GARBAGE_ARGS;
    case 1: return nfs_getattr(c);
    case 2: return nfs_setattr(c);
    case 3: return nfs_lookup(c);
    case 4: return nfs_access(c);
    case 6: return nfs_read(c);
    case 7: return nfs_write(c);
    case 8: return nfs_create(c);
    case 9: return nfs_mkdir(c);
    case 12: return nfs_remove(c);
    case 13: return nfs_rmdir(c);
    case 14: return nfs_rename(c);
    case 16: return nfs_readdir(c);
    case 17: return nfs_readdirplus(c);
    case 18: return nfs_fsstat(c);
    case 19: return nfs_fsinfo(c);
    case 20: return nfs_pathconf(c);
    case 21: return nfs_commit(c);
    case 5:
    case 10:
    case 11:
    case 15:
        return nfs_notsupp(c, proc);
    default:
        return PROC_UNAVAIL;
    }
}

// MOUNT v3: any existing directory may be mounted; "/" is the export.
static int mount_dispatch(Call *c, uint32_t proc)
{
    size_t len = 0;
    const uint8_t *dirpath = NULL;
    if (proc == 1 || proc == 3) {
        dirpath = get_opaque(c->x, SF_NFS_MAX_CALL, &len);
        if (!dirpath)
            return GARBAGE_ARGS;
    }
    if (proc > 5 || !args_done(c->x))
        return proc > 5 ? PROC_UNAVAIL : GARBAGE_ARGS;
    if (proc == 1) {
        while (len > 1 && dirpath[len - 1] == '/')
            len--;
        Obj obj;
        uint32_t status = 0;
        if (len >= SF_NFS_PATH_MAX) {
            status = MNT3ERR_NAMETOOLONG;
        } else {
            memcpy(obj.path, dirpath, len);
            obj.path[len] = 0;
            obj.len = len;
            if (memchr(dirpath, 0, len) ||
                !sf_index_exists(c->nfs->index, obj.path, &obj.is_dir))
                status = MNT3ERR_NOENT;
            else if (!obj.is_dir)
                status = MNT3ERR_NOTDIR;
        }
        put32(c->o, status);
        if (!status) {
            put_fh(c->o, obj.path, obj.len);
            put32(c->o, 2); // auth flavors
            put32(c->o, AUTH_SYS);
            put32(c->o, AUTH_NONE);
        }
    } else if (proc == 2) {
        put32(c->o, 0); // DUMP: no mount list kept
    } else if (proc == 5) {
        put32(c->o, 1); // EXPORT: "/" to everyone
        put_opaque(c->o, "/", 1);
        put32(c->o, 0);
        put32(c->o, 0);
    }
    return ACCEPT_SUCCESS; // NULL, UMNT, UMNTALL: void
}

// portmap v2 on the same port, for clients that always ask it (port 111).
static int portmap_dispatch(Call *c, uint32_t proc)
{
    static const uint32_t maps[][2] = {
        {SF_RPC_PROG_PORTMAP, 2}, {SF_RPC_PROG_MOUNT, 3}, {SF_RPC_PROG_NFS, 3}};
    uint32_t prog = 0, vers = 0, prot = 0;
    if (proc >= 1 && proc <= 3) {
        prog = get32(c->x);
        vers = get32(c->x);
        prot = get32(c->x);
        (void)get32(c->x);
    }
    if (proc > 4)
        return PROC_UNAVAIL;
    if (!args_done(c->x))
        return GARBAGE_ARGS;
    if (proc == 1 || proc == 2) {
        put32(c->o, 0); // SET/UNSET refused
    } else if (proc == 3) {
        uint32_t port = 0;
        for (unsigned i = 0; i < 3; i++)
            if (prot == IPPROTO_TCP_NUM && maps[i][0] == prog &&
                maps[i][1] == vers)
                port = c->nfs->port;
        put32(c->o, port);
    } else if (proc == 4) {
        for (unsigned i = 0; i < 3; i++) {
            put32(c->o, 1);
            put32(c->o, maps[i][0]);
            put32(c->o, maps[i][1]);
            put32(c->o, IPPROTO_TCP_NUM);
            put32(c->o, c->nfs->port);
        }
        put32(c->o, 0);
    }
    return ACCEPT_SUCCESS;
}

// Credentials: AUTH_NONE or a well-formed AUTH_SYS; neither is trusted.
static bool check_cred(Xin *x)
{
    uint32_t flavor = get32(x);
    size_t len = 0;
    const uint8_t *body = get_opaque(x, AUTH_BODY_MAX, &len);
    if (!body)
        return false;
    if (flavor == AUTH_NONE)
        return len == 0;
    if (flavor != AUTH_SYS)
        return false;
    Xin sys = {body, len, 0, true};
    size_t name_len = 0, gid_count = 0;
    (void)get32(&sys); // stamp
    (void)get_opaque(&sys, 255, &name_len);
    (void)get32(&sys); // uid
    (void)get32(&sys); // gid
    gid_count = get32(&sys);
    if (gid_count > 16)
        return false;
    for (size_t i = 0; i < gid_count; i++)
        (void)get32(&sys);
    return args_done(&sys);
}

bool sf_nfs_init(SfNfs *nfs, SfWal *wal, SfIndex *index, const char *path,
                 uint64_t write_verf, uint32_t uid, uint32_t gid, uint16_t port)
{
    if (!nfs || !wal || !index)
        return false;
    memset(nfs, 0, sizeof *nfs);
    nfs->wal = wal;
    nfs->index = index;
    nfs->path = path;
    nfs->write_verf = write_verf;
    nfs->uid = uid;
    nfs->gid = gid;
    nfs->port = port;
    return true;
}

bool sf_nfs_handle(SfNfs *nfs, const uint8_t *call, size_t call_len,
                   uint8_t *reply, size_t capacity, size_t *reply_len)
{
    if (!nfs || !call || !reply || !reply_len)
        return false;
    Xin x = {call, call_len, 0, true};
    uint32_t xid = get32(&x);
    uint32_t type = get32(&x);
    uint32_t rpcvers = get32(&x), prog = get32(&x), vers = get32(&x),
             proc = get32(&x);
    if (!x.ok || type != RPC_CALL)
        return false;
    Xout o = {reply, capacity, 0, true};
    put32(&o, xid);
    put32(&o, RPC_REPLY);
    if (rpcvers != 2) {
        put32(&o, MSG_DENIED);
        put32(&o, RPC_MISMATCH);
        put32(&o, 2);
        put32(&o, 2);
    } else if (!check_cred(&x)) {
        put32(&o, MSG_DENIED);
        put32(&o, AUTH_ERROR);
        put32(&o, AUTH_BADCRED);
    } else {
        uint32_t verf_flavor = get32(&x);
        size_t verf_len = 0;
        bool verf_ok = get_opaque(&x, AUTH_BODY_MAX, &verf_len) &&
                       verf_flavor == AUTH_NONE;
        if (!verf_ok) {
            put32(&o, MSG_DENIED);
            put32(&o, AUTH_ERROR);
            put32(&o, AUTH_BADVERF);
        } else {
            put32(&o, MSG_ACCEPTED);
            put32(&o, AUTH_NONE);
            put32(&o, 0);
            size_t stat_pos = o.pos;
            put32(&o, ACCEPT_SUCCESS);
            Call c = {nfs, &x, &o};
            int stat;
            uint32_t low = 0, high = 0;
            if (prog == SF_RPC_PROG_NFS && vers == 3)
                stat = nfs_dispatch(&c, proc);
            else if (prog == SF_RPC_PROG_MOUNT && vers == 3)
                stat = mount_dispatch(&c, proc);
            else if (prog == SF_RPC_PROG_PORTMAP && vers == 2)
                stat = portmap_dispatch(&c, proc);
            else if (prog == SF_RPC_PROG_NFS || prog == SF_RPC_PROG_MOUNT)
                stat = PROG_MISMATCH, low = high = 3;
            else if (prog == SF_RPC_PROG_PORTMAP)
                stat = PROG_MISMATCH, low = high = 2;
            else
                stat = PROG_UNAVAIL;
            if (!o.ok && stat == ACCEPT_SUCCESS)
                stat = SYSTEM_ERR; // reply larger than the buffer
            if (stat != ACCEPT_SUCCESS) {
                o.pos = stat_pos;
                o.ok = true;
                put32(&o, (uint32_t)stat);
                if (stat == PROG_MISMATCH) {
                    put32(&o, low);
                    put32(&o, high);
                }
            }
        }
    }
    if (!o.ok)
        return false;
    *reply_len = o.pos;
    return true;
}
