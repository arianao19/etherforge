#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700 // glibc < 2.12 shows pread/mkstemp only with XSI
#include "nfs.h"

#undef NDEBUG // checks have side effects: never compile them out
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include "os.h"
#else
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>
#endif

// RPC calls are encoded by hand here, independent of nfs.c's XDR code.
enum {
    NFS = SF_RPC_PROG_NFS,
    MNT = SF_RPC_PROG_MOUNT,
    PMAP = SF_RPC_PROG_PORTMAP,
    OK = 0,
    NOENT = 2,
    IO = 5,
    EXIST = 17,
    XDEV = 18,
    NOTDIR = 20,
    ISDIR = 21,
    INVAL = 22,
    FBIG = 27,
    NAMETOOLONG = 63,
    NOTEMPTY = 66,
    STALE = 70,
    BADHANDLE = 10001,
    NOT_SYNC = 10002,
    NOTSUPP = 10004,
    TOOSMALL = 10005,
    VERF = 0x5eed
};

static SfWal wal;
static SfIndex index_store;
static SfNfs nfs;
static uint8_t call[SF_NFS_MAX_CALL + 64];
static uint8_t reply[SF_NFS_MAX_REPLY];
static size_t call_len, reply_len, rpos;
static uint32_t xid = 1000;

static void w32(uint32_t v)
{
    assert(call_len + 4 <= sizeof call);
    call[call_len++] = (uint8_t)(v >> 24);
    call[call_len++] = (uint8_t)(v >> 16);
    call[call_len++] = (uint8_t)(v >> 8);
    call[call_len++] = (uint8_t)v;
}

static void w64(uint64_t v)
{
    w32((uint32_t)(v >> 32));
    w32((uint32_t)v);
}

static void wfixed(const void *data, size_t len)
{
    assert(call_len + len + 3 <= sizeof call);
    if (len)
        memcpy(call + call_len, data, len);
    call_len += len;
    while (call_len % 4)
        call[call_len++] = 0;
}

static void wopaque(const void *data, size_t len)
{
    w32((uint32_t)len);
    wfixed(data, len);
}

static void wstr(const char *text)
{
    wopaque(text, strlen(text));
}

// Call header with AUTH_SYS (uid 4242: not trusted, not checked).
static void begin(uint32_t prog, uint32_t vers, uint32_t proc)
{
    call_len = 0;
    w32(++xid);
    w32(0);
    w32(2);
    w32(prog);
    w32(vers);
    w32(proc);
    w32(1);
    w32(28); // stamp, "test", uid, gid, one gid
    w32(7);
    wstr("test");
    w32(4242);
    w32(4242);
    w32(1);
    w32(20);
    w32(0);
    w32(0);
}

static uint32_t r32(void)
{
    assert(rpos + 4 <= reply_len);
    const uint8_t *p = reply + rpos;
    rpos += 4;
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 |
           p[3];
}

static uint64_t r64(void)
{
    uint64_t high = r32();
    return high << 32 | r32();
}

static const uint8_t *ropaque(size_t *len)
{
    *len = r32();
    size_t padded = (*len + 3) & ~(size_t)3;
    assert(rpos + padded <= reply_len);
    for (size_t i = *len; i < padded; i++)
        assert(reply[rpos + i] == 0); // XDR pads with zeros
    const uint8_t *data = reply + rpos;
    rpos += padded;
    return data;
}

static bool run(size_t capacity)
{
    rpos = 0;
    reply_len = 0;
    return sf_nfs_handle(&nfs, call, call_len, reply, capacity, &reply_len);
}

// Sends the call; returns the accept_stat after checking the RPC header.
static uint32_t send_call(void)
{
    assert(run(sizeof reply));
    assert(reply_len <= sizeof reply);
    assert(r32() == xid);
    assert(r32() == 1); // REPLY
    assert(r32() == 0); // MSG_ACCEPTED
    assert(r32() == 0 && r32() == 0); // verifier AUTH_NONE
    return r32();
}

static void send_ok(void)
{
    assert(send_call() == 0);
}

static void done(void)
{
    assert(rpos == reply_len);
}

typedef struct {
    uint32_t type, mode, nlink, uid, gid;
    uint64_t size, fileid, mtime, ctime;
} Fattr;

static Fattr rfattr(void)
{
    Fattr a;
    a.type = r32();
    a.mode = r32();
    a.nlink = r32();
    a.uid = r32();
    a.gid = r32();
    a.size = r64();
    assert(r64() == a.size); // used
    assert(r64() == 0);      // rdev
    (void)r64();             // fsid
    a.fileid = r64();
    uint64_t atime = r64();
    a.mtime = r64();
    a.ctime = r64();
    assert(atime == a.mtime);
    assert((a.mtime & 0xffffffffu) < 1000000000u);
    assert((a.ctime & 0xffffffffu) < 1000000000u);
    return a;
}

static bool rpost(Fattr *a)
{
    uint32_t follows = r32();
    assert(follows <= 1);
    if (follows) {
        Fattr got = rfattr();
        if (a)
            *a = got;
    }
    return follows;
}

static void rwcc(bool *pre, bool *post)
{
    uint32_t have_pre = r32();
    assert(have_pre <= 1);
    if (have_pre) {
        (void)r64();
        (void)r64();
        (void)r64();
    }
    bool have_post = rpost(NULL);
    if (pre)
        *pre = have_pre;
    if (post)
        *post = have_post;
}

typedef struct {
    uint8_t bytes[64];
    size_t len;
} Fh;

static void be64_test(uint8_t *p, uint64_t v)
{
    for (unsigned i = 0; i < 8; i++)
        p[i] = (uint8_t)(v >> (56 - 8 * i));
}

static void remote_v3_nfs(uint32_t origin, uint64_t oseq, uint64_t lamport,
                          const char *path, const char *data, size_t len,
                          uint64_t mtime)
{
    char scratch[64];
    snprintf(scratch, sizeof scratch, "/tmp/semfs-nfs-peer-XXXXXX");
    int fd = mkstemp(scratch);
    assert(fd >= 0 && close(fd) == 0 && unlink(scratch) == 0);
    SfWal peer;
    assert(sf_wal_open(&peer, scratch, true, true));
    static uint8_t value[SF_WAL_VALUE_MAX];
    size_t hdr = SF_VERSION_HEAD;
    be64_test(value, len);
    be64_test(value + 8, mtime);
    value[16] = 0;
    value[17] = 0;
    memcpy(value + hdr, data, len);
    uint8_t key[SF_WAL_KEY_MAX];
    size_t plen = strlen(path);
    key[0] = 'p';
    memcpy(key + 1, path, plen);
    SfStamp stamp = {origin, oseq, lamport};
    assert(sf_wal_append_version(&peer, 3, &stamp, SF_WAL_PUT, key, plen + 1,
                                 value, hdr + len, NULL));
    static uint8_t record[SF_WAL_RECORD_MAX];
    size_t rlen = 0;
    assert(sf_wal_read(&peer, 1, record, sizeof record, &rlen));
    assert(sf_index_commit_remote(&index_store, &wal, record, rlen) ==
           SF_INDEX_REMOTE_APPLIED);
    assert(sf_wal_close(&peer) && unlink(scratch) == 0);
}



static void wfh(const Fh *fh)
{
    wopaque(fh->bytes, fh->len);
}

static Fh rfh(void)
{
    Fh fh;
    const uint8_t *data = ropaque(&fh.len);
    assert(fh.len >= 1 && fh.len <= 64);
    memcpy(fh.bytes, data, fh.len);
    return fh;
}

static bool same_fh(const Fh *a, const Fh *b)
{
    return a->len == b->len && !memcmp(a->bytes, b->bytes, a->len);
}

static uint64_t fnv_bytes(const void *data, size_t len)
{
    const uint8_t *p = data;
    uint64_t hash = UINT64_C(1469598103934665603);
    for (size_t i = 0; i < len; i++) {
        hash ^= p[i];
        hash *= UINT64_C(1099511628211);
    }
    return hash;
}

static uint64_t fnv(const char *text)
{
    return fnv_bytes(text, strlen(text));
}

static Fh mount_path(const char *path, uint32_t expect)
{
    begin(MNT, 3, 1);
    wstr(path);
    send_ok();
    assert(r32() == expect);
    Fh fh = {{0}, 0};
    if (!expect) {
        fh = rfh();
        assert(r32() == 2 && r32() == 1 && r32() == 0); // AUTH_SYS, NONE
    }
    done();
    return fh;
}

static uint32_t getattr(const Fh *fh, Fattr *a)
{
    begin(NFS, 3, 1);
    wfh(fh);
    send_ok();
    uint32_t status = r32();
    if (!status) {
        Fattr got = rfattr();
        if (a)
            *a = got;
    }
    done();
    return status;
}

static uint32_t lookup(const Fh *dir, const void *name, size_t name_len,
                       Fh *out)
{
    begin(NFS, 3, 3);
    wfh(dir);
    wopaque(name, name_len);
    send_ok();
    uint32_t status = r32();
    if (!status) {
        Fh fh = rfh();
        if (out)
            *out = fh;
        assert(rpost(NULL));
    }
    rpost(NULL);
    done();
    return status;
}

// how: 0 UNCHECKED, 1 GUARDED, 2 EXCLUSIVE (verf), 3 = MKDIR.
static uint32_t make(const Fh *dir, const char *name, unsigned how,
                     uint64_t verf, int64_t size, Fh *out)
{
    begin(NFS, 3, how == 3 ? 9 : 8);
    wfh(dir);
    wstr(name);
    if (how < 3)
        w32(how);
    if (how == 2) {
        w64(verf);
    } else {
        w32(1); // mode 0600: accepted, not stored
        w32(0600);
        w32(0);
        w32(0);
        if (size >= 0) {
            w32(1);
            w64((uint64_t)size);
        } else {
            w32(0);
        }
        w32(1); // atime: server time
        w32(2); // mtime: client time
        w64(12345);
    }
    send_ok();
    uint32_t status = r32();
    if (!status) {
        assert(r32() == 1);
        Fh fh = rfh();
        if (out)
            *out = fh;
        assert(rpost(NULL));
    }
    bool pre = false, post = false;
    rwcc(&pre, &post);
    assert(pre == post);
    done();
    return status;
}

typedef struct {
    uint32_t status, count, committed;
    uint64_t verf, size_before, size_after;
} WriteResult;

static WriteResult write_at(const Fh *fh, uint64_t offset, const void *data,
                            size_t len, uint32_t stable)
{
    begin(NFS, 3, 7);
    wfh(fh);
    w64(offset);
    w32((uint32_t)len);
    w32(stable);
    wopaque(data, len);
    WriteResult result = {0, 0, 0, 0, 0, 0};
    send_ok();
    result.status = r32();
    if (r32()) {
        result.size_before = r64();
        (void)r64();
        (void)r64();
    }
    Fattr a;
    if (rpost(&a))
        result.size_after = a.size;
    if (!result.status) {
        result.count = r32();
        result.committed = r32();
        result.verf = r64();
    }
    done();
    return result;
}

static size_t read_at(const Fh *fh, uint64_t offset, uint32_t count,
                      uint8_t *out, bool *eof, uint32_t *status)
{
    begin(NFS, 3, 6);
    wfh(fh);
    w64(offset);
    w32(count);
    send_ok();
    *status = r32();
    rpost(NULL);
    size_t len = 0;
    if (!*status) {
        uint32_t n = r32();
        *eof = r32();
        const uint8_t *data = ropaque(&len);
        assert(len == n && len <= count);
        if (len)
            memcpy(out, data, len);
    }
    done();
    return len;
}

static void expect_content(const Fh *fh, const char *text)
{
    uint8_t buf[256];
    bool eof = false;
    uint32_t status = 1;
    size_t len = read_at(fh, 0, sizeof buf, buf, &eof, &status);
    assert(!status && eof && len == strlen(text) && !memcmp(buf, text, len));
}

static uint32_t unlink_name(const Fh *dir, const char *name, bool rmdir)
{
    begin(NFS, 3, rmdir ? 13 : 12);
    wfh(dir);
    wstr(name);
    send_ok();
    uint32_t status = r32();
    rwcc(NULL, NULL);
    done();
    return status;
}

static uint32_t rename_name(const Fh *from_dir, const char *from,
                            const Fh *to_dir, const char *to)
{
    begin(NFS, 3, 14);
    wfh(from_dir);
    wstr(from);
    wfh(to_dir);
    wstr(to);
    send_ok();
    uint32_t status = r32();
    rwcc(NULL, NULL);
    rwcc(NULL, NULL);
    done();
    return status;
}

static uint32_t setattr_size(const Fh *fh, int64_t size, bool guard,
                             uint64_t ctime)
{
    begin(NFS, 3, 2);
    wfh(fh);
    w32(1); // mode
    w32(0755);
    w32(1); // uid
    w32(0);
    w32(1); // gid
    w32(0);
    if (size >= 0) {
        w32(1);
        w64((uint64_t)size);
    } else {
        w32(0);
    }
    w32(1);
    w32(1);
    w32(guard);
    if (guard)
        w64(ctime);
    send_ok();
    uint32_t status = r32();
    bool pre = false, post = false;
    rwcc(&pre, &post);
    assert(pre == post);
    done();
    return status;
}

// One READDIR page of at most count bytes; names collected in order.
typedef struct {
    char names[64][32];
    uint64_t cookies[64];
    size_t count;
    bool eof;
} Page;

static uint32_t readdir_page(const Fh *dir, uint64_t cookie, uint32_t count,
                             Page *page)
{
    begin(NFS, 3, 16);
    wfh(dir);
    w64(cookie);
    w64(0);
    w32(count);
    send_ok();
    uint32_t status = r32();
    rpost(NULL);
    page->count = 0;
    if (status) {
        done();
        return status;
    }
    (void)r64(); // cookieverf
    // count bounds the whole READDIR3resok.
    assert(reply_len - 28 <= count);
    while (r32()) {
        assert(page->count < 64);
        (void)r64();
        size_t len = 0;
        const uint8_t *name = ropaque(&len);
        assert(len < 32 && !memchr(name, 0, len)); // "." is 1 byte, not 2
        memcpy(page->names[page->count], name, len);
        page->names[page->count][len] = 0;
        page->cookies[page->count] = r64();
        page->count++;
    }
    page->eof = r32();
    done();
    return status;
}

static void test_rpc(void)
{
    // NULL on each program.
    uint32_t progs[][2] = {{NFS, 3}, {MNT, 3}, {PMAP, 2}};
    for (unsigned i = 0; i < 3; i++) {
        begin(progs[i][0], progs[i][1], 0);
        send_ok();
        done();
    }
    // Trailing bytes after the arguments are garbage.
    begin(NFS, 3, 0);
    w32(0);
    assert(send_call() == 4);
    done();
    // Program, version, procedure.
    begin(424242, 1, 0);
    assert(send_call() == 1);
    done();
    begin(NFS, 2, 0);
    assert(send_call() == 2 && r32() == 3 && r32() == 3);
    done();
    begin(NFS, 4, 0);
    assert(send_call() == 2 && r32() == 3 && r32() == 3);
    done();
    begin(MNT, 1, 0);
    assert(send_call() == 2 && r32() == 3 && r32() == 3);
    done();
    begin(PMAP, 4, 0);
    assert(send_call() == 2 && r32() == 2 && r32() == 2);
    done();
    begin(NFS, 3, 22);
    assert(send_call() == 3);
    done();
    begin(MNT, 3, 6);
    assert(send_call() == 3);
    done();
    begin(PMAP, 2, 5);
    assert(send_call() == 3);
    done();
    // RPC version 3: MSG_DENIED RPC_MISMATCH 2..2.
    begin(NFS, 3, 0);
    call[11] = 3;
    assert(run(sizeof reply));
    assert(r32() == xid && r32() == 1 && r32() == 1 && r32() == 0 &&
           r32() == 2 && r32() == 2);
    done();
    // AUTH_NONE with an empty body is accepted.
    call_len = 0;
    w32(++xid);
    w32(0);
    w32(2);
    w32(NFS);
    w32(3);
    w32(0);
    w32(0);
    w32(0);
    w32(0);
    w32(0);
    send_ok();
    done();
    struct {
        uint32_t flavor;
        uint32_t body[8];
        unsigned words;
    } bad[] = {
        {0, {1}, 1},                // AUTH_NONE with a body
        {6, {0}, 0},                // RPCSEC_GSS: not offered
        {1, {0, 0}, 2},             // AUTH_SYS truncated
        {1, {0, 0, 1, 2, 17}, 5},   // 17 gids
        {1, {0, 300}, 2},           // machine name over 255
        {1, {0, 0, 1, 2, 0, 9}, 6}, // trailing word in the body
    };
    for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        call_len = 0;
        w32(++xid);
        w32(0);
        w32(2);
        w32(NFS);
        w32(3);
        w32(0);
        w32(bad[i].flavor);
        w32(bad[i].words * 4);
        for (unsigned j = 0; j < bad[i].words; j++)
            w32(bad[i].body[j]);
        w32(0);
        w32(0);
        assert(run(sizeof reply));
        assert(r32() == xid && r32() == 1 && r32() == 1 && r32() == 1 &&
               r32() == 1); // AUTH_ERROR AUTH_BADCRED
        done();
    }
    // 16 gids is the AUTH_SYS maximum (RFC 5531), so it must be accepted.
    call_len = 0;
    w32(++xid);
    w32(0);
    w32(2);
    w32(NFS);
    w32(3);
    w32(0);
    w32(1);
    w32(21 * 4); // stamp, empty name, uid, gid, 16 gids
    for (unsigned i = 0; i < 4; i++)
        w32(0);
    w32(16);
    for (unsigned i = 0; i < 16; i++)
        w32(i);
    w32(0);
    w32(0);
    send_ok();
    done();
    // Credential body over 400 bytes.
    begin(NFS, 3, 0);
    call_len = 28;
    w32(404);
    for (unsigned i = 0; i < 101; i++)
        w32(0);
    w32(0);
    w32(0);
    assert(run(sizeof reply) && reply_len == 20);
    // Verifier with a flavor: AUTH_BADVERF.
    begin(NFS, 3, 0);
    call_len -= 8;
    w32(1);
    w32(0);
    assert(run(sizeof reply));
    assert(r32() == xid && r32() == 1 && r32() == 1 && r32() == 1 &&
           r32() == 3);
    done();
    // Not a call, or too short to answer: the connection is dropped.
    begin(NFS, 3, 0);
    call[7] = 1;
    assert(!run(sizeof reply));
    begin(NFS, 3, 0);
    for (size_t len = 0; len < 24; len++) {
        call_len = len;
        assert(!run(sizeof reply));
    }
    // A reply buffer too small for even the header: dropped.
    begin(NFS, 3, 0);
    assert(!run(20));
    assert(run(24) && reply_len == 24);
}

static void test_mount_portmap(void)
{
    Fh root = mount_path("/", 0);
    Fh again = mount_path("///", 0);
    assert(same_fh(&again, &root));
    mount_path("/missing", 2);
    // A trailing slash after a real name is dropped, not only after "/".
    assert(sf_index_write(&index_store, &wal, "/mnt/f", 0, "m", 1, NULL));
    Fh mnt = mount_path("/mnt", 0), slashed = mount_path("/mnt//", 0);
    assert(same_fh(&mnt, &slashed));
    mount_path("relative", 2);
    static char longpath[1100];
    memset(longpath, 'a', sizeof longpath - 1);
    longpath[0] = '/';
    longpath[sizeof longpath - 1] = 0;
    mount_path(longpath, 63);
    // EXPORT: "/" with no groups.
    begin(MNT, 3, 5);
    send_ok();
    size_t len = 0;
    assert(r32() == 1);
    const uint8_t *dir = ropaque(&len);
    assert(len == 1 && dir[0] == '/' && r32() == 0 && r32() == 0);
    done();
    begin(MNT, 3, 2); // DUMP: empty
    send_ok();
    assert(r32() == 0);
    done();
    begin(MNT, 3, 3); // UMNT: void
    wstr("/");
    send_ok();
    done();
    begin(MNT, 3, 4); // UMNTALL: void
    send_ok();
    done();
    begin(MNT, 3, 1); // MNT without its path
    assert(send_call() == 4);
    done();
    // portmap GETPORT: TCP NFS v3, MOUNT v3, portmap v2 only.
    uint32_t q[][4] = {{NFS, 3, 6, 20490}, {MNT, 3, 6, 20490},
                       {PMAP, 2, 6, 20490}, {NFS, 3, 17, 0},
                       {NFS, 2, 6, 0}, {100021, 4, 6, 0}};
    for (unsigned i = 0; i < 6; i++) {
        begin(PMAP, 2, 3);
        w32(q[i][0]);
        w32(q[i][1]);
        w32(q[i][2]);
        w32(0);
        send_ok();
        assert(r32() == q[i][3]);
        done();
    }
    begin(PMAP, 2, 4);
    send_ok();
    for (unsigned i = 0; i < 3; i++)
        assert(r32() == 1 && r32() && r32() && r32() == 6 && r32() == 20490);
    assert(r32() == 0);
    done();
    begin(PMAP, 2, 1); // SET: refused
    w32(1);
    w32(1);
    w32(6);
    w32(1);
    send_ok();
    assert(r32() == 0);
    done();
}

static void test_long_conflict_handle(const Fh *root)
{
    Fh dir;
    assert(make(root, "ld", 3, 0, -1, &dir) == OK);
    remote_v3_nfs(101, 1, 1, "/ld/report.txt", "one", 3, 1000000000);
    remote_v3_nfs(202, 1, 2, "/ld/report.txt", "two", 3, 1000000000);
    SfIndexEntry entries[4];
    size_t count = 0;
    assert(sf_index_list(&index_store, "/ld", entries, 4, &count));
    char base[256];
    size_t base_len = 0;
    for (size_t i = 0; i < count; i++) {
        if (entries[i].name_len < sizeof base - 1) {
            memcpy(base, entries[i].name, entries[i].name_len);
            base[entries[i].name_len] = 0;
            if (strstr(base, ".sync-conflict-")) {
                base_len = entries[i].name_len;
                break;
            }
        }
    }
    assert(base_len && strlen("/ld/") + base_len > 45);
    Fh fh;
    assert(lookup(&dir, base, base_len, &fh) == OK && fh.len == 64);
    Fattr a;
    assert(getattr(&fh, &a) == OK && a.size == 3);
    expect_content(&fh, "one");
    // The first write makes it a real file; the handle stays good for more.
    assert(write_at(&fh, 0, "ONE", 3, 2).status == OK);
    assert(write_at(&fh, 3, "+", 1, 2).status == OK);
    expect_content(&fh, "ONE+");
    assert(unlink_name(&dir, base, false) == OK);
    assert(getattr(&fh, NULL) == STALE);
    assert(lookup(&dir, base, base_len, NULL) == NOENT);
}

static void test_handles(const Fh *root)
{
    Fattr a;
    assert(getattr(root, &a) == OK);
    assert(a.type == 2 && a.mode == 0755 && a.nlink == 2 && a.uid == 501 &&
           a.gid == 20 && a.size == 0 && a.fileid == fnv("/"));
    // Forged or damaged handles.
    Fh bad = *root;
    bad.bytes[0] = 3;
    assert(getattr(&bad, NULL) == BADHANDLE);
    bad = *root;
    bad.bytes[3] ^= 1;
    assert(getattr(&bad, NULL) == BADHANDLE);
    bad = *root;
    bad.len = 5;
    assert(getattr(&bad, NULL) == BADHANDLE);
    bad = *root;
    bad.bytes[bad.len++] = 'x'; // length field disagrees
    assert(getattr(&bad, NULL) == BADHANDLE);
    bad.len = 0;
    assert(getattr(&bad, NULL) == BADHANDLE);
    // Over 64 bytes: not even decoded.
    begin(NFS, 3, 1);
    w32(65);
    uint8_t big[68] = {1};
    wfixed(big, 65);
    assert(send_call() == 4);
    done();
    // A NUL inside the path must not alias "/a".
    Fh file;
    assert(make(root, "a", 1, 0, -1, &file) == OK);
    Fh nul;
    memset(&nul, 0, sizeof nul);
    nul.bytes[0] = 2;
    nul.len = 24;
    uint64_t h = fnv_bytes("/a\0zz", 5);
    for (unsigned i = 0; i < 8; i++)
        nul.bytes[1 + i] = (uint8_t)(h >> (56 - 8 * i));
    nul.bytes[17] = 0;
    nul.bytes[18] = 5;
    memcpy(nul.bytes + 19, "/a\0zz", 5);
    assert(getattr(&nul, NULL) == BADHANDLE);
    // Stable: the same path always gets the same handle; gone -> STALE.
    Fh same;
    assert(lookup(root, "a", 1, &same) == OK && same_fh(&same, &file));
    assert(unlink_name(root, "a", false) == OK);
    assert(getattr(&file, NULL) == STALE);
    assert(lookup(&file, "x", 1, NULL) == STALE);
    // Recreated at the same path: the old handle stays stale.
    assert(make(root, "a", 1, 0, -1, &same) == OK && !same_fh(&same, &file));
    assert(getattr(&file, NULL) == STALE);
    assert(getattr(&same, NULL) == OK);
    // Long paths keep a tail in the handle and are found by a scan.
    Fh d = *root;
    char name[40];
    for (unsigned i = 0; i < 4; i++) {
        snprintf(name, sizeof name, "directory-level-%u-padding", i);
        assert(make(&d, name, 3, 0, -1, &d) == OK);
    }
    assert(d.len == 64);
    Fh deep;
    assert(make(&d, "leaf", 0, 0, -1, &deep) == OK && deep.len == 64);
    assert(write_at(&deep, 0, "deep", 4, 2).status == OK);
    expect_content(&deep, "deep");
    Fh up;
    assert(lookup(&deep, "..", 2, NULL) == NOTDIR);
    assert(lookup(&d, "..", 2, &up) == OK && up.len == 64);
    assert(lookup(&d, ".", 1, &up) == OK && same_fh(&up, &d));
    assert(lookup(root, "..", 2, &up) == OK && same_fh(&up, root));
    assert(getattr(&d, &a) == OK && a.type == 2);
    // Damage in the stored tail: nothing matches it any more.
    Fh damaged = deep;
    damaged.bytes[63] ^= 1;
    assert(getattr(&damaged, NULL) == STALE);
    assert(unlink_name(&d, "leaf", false) == OK);
    assert(getattr(&deep, NULL) == STALE);
    // Implicit directories (only a prefix of a key) resolve too.
    assert(sf_index_write(&index_store, &wal, "/implicit/sub/file", 0, "i", 1,
                          NULL));
    Fh imp;
    assert(lookup(root, "implicit", 8, &imp) == OK);
    assert(getattr(&imp, &a) == OK && a.type == 2);
    assert(lookup(&imp, "sub", 3, &imp) == OK);
    Fh leaf;
    assert(lookup(&imp, "file", 4, &leaf) == OK);
    expect_content(&leaf, "i");
}

static void test_names(const Fh *root)
{
    // Every name length 1..9: each XDR pad length, and the field after the
    // name (the second name, the attributes, the data) must still line up.
    char name[16];
    Fh dir;
    assert(make(root, "pad", 3, 0, -1, &dir) == OK);
    for (unsigned len = 1; len <= 9; len++) {
        memset(name, 'a' + (int)len, len);
        name[len] = 0;
        Fh fh, found;
        assert(make(&dir, name, 1, 0, -1, &fh) == OK);
        assert(lookup(&dir, name, len, &found) == OK && same_fh(&found, &fh));
        char to[16];
        memset(to, 'A' + (int)len, len + 1);
        to[len + 1] = 0;
        assert(rename_name(&dir, name, &dir, to) == OK);
        assert(lookup(&dir, to, len + 1, &fh) == OK);
        assert(lookup(&dir, name, len, NULL) == NOENT);
        assert(write_at(&fh, 0, to, len + 1, 0).status == OK);
        expect_content(&fh, to);
    }
    // Name rules.
    assert(make(root, ".", 1, 0, -1, NULL) == EXIST);
    assert(make(root, "..", 3, 0, -1, NULL) == EXIST);
    assert(make(root, "a/b", 1, 0, -1, NULL) == INVAL);
    assert(make(root, "", 1, 0, -1, NULL) == INVAL);
    char long_name[300];
    memset(long_name, 'n', 256);
    long_name[256] = 0;
    assert(make(root, long_name, 1, 0, -1, NULL) == NAMETOOLONG);
    long_name[255] = 0;
    assert(make(root, long_name, 1, 0, -1, NULL) == OK);
    assert(unlink_name(root, long_name, false) == OK);
    assert(lookup(root, "a/b", 3, NULL) == NOENT);
    assert(lookup(root, "a\0b", 3, NULL) == NOENT);
    // A path past the 1023-byte key limit.
    Fh d = *root;
    memset(long_name, 'p', 250);
    long_name[250] = 0;
    for (unsigned i = 0; i < 4; i++) {
        long_name[0] = (char)('0' + i);
        assert(make(&d, long_name, 3, 0, -1, &d) == OK);
    }
    assert(make(&d, "name-that-passes-1023-bytes", 1, 0, -1, NULL) == NAMETOOLONG);
    assert(make(&d, "ok", 1, 0, -1, NULL) == OK);
    // Exactly at the limit: d is 1004 bytes, so "/" + 18 is 1023, + 19 is 1024.
    memset(long_name, 'q', 19);
    long_name[19] = 0;
    assert(make(&d, long_name, 1, 0, -1, NULL) == NAMETOOLONG);
    long_name[18] = 0;
    assert(make(&d, long_name, 1, 0, -1, NULL) == OK);
    // A dot inside a name is an ordinary name, not "..".
    Fh dotted, found;
    assert(make(root, "x.y", 1, 0, -1, &dotted) == OK);
    assert(lookup(root, "x.y", 3, &found) == OK && same_fh(&found, &dotted));
}

static void test_create_modes(const Fh *root)
{
    Fh fh, again;
    assert(make(root, "u", 0, 0, -1, &fh) == OK);
    assert(write_at(&fh, 0, "keep", 4, 2).status == OK);
    // UNCHECKED on an existing file opens it; a size truncates it.
    assert(make(root, "u", 0, 0, -1, &again) == OK && same_fh(&fh, &again));
    expect_content(&fh, "keep");
    assert(make(root, "u", 0, 0, 2, &again) == OK);
    expect_content(&fh, "ke");
    assert(make(root, "u", 1, 0, -1, NULL) == EXIST);
    assert(make(root, "sized", 1, 0, 3, &fh) == OK);
    uint8_t buf[8];
    bool eof = false;
    uint32_t status = 1;
    assert(read_at(&fh, 0, 8, buf, &eof, &status) == 3 &&
           !memcmp(buf, "\0\0\0", 3));
    assert(make(root, "huge", 1, 0, SF_FILE_MAX + 1, NULL) == FBIG);
    assert(lookup(root, "huge", 4, NULL) == NOENT);
    // EXCLUSIVE: a replay with the same verifier succeeds, others fail.
    assert(make(root, "x", 2, 77, -1, &fh) == OK);
    assert(make(root, "x", 2, 77, -1, &again) == OK && same_fh(&fh, &again));
    assert(make(root, "x", 2, 78, -1, NULL) == EXIST);
    assert(make(root, "u", 2, 77, -1, NULL) == EXIST);
    // A file made after that one was removed is not the replay's.
    assert(unlink_name(root, "x", false) == OK);
    assert(make(root, "x", 1, 0, -1, NULL) == OK);
    assert(make(root, "x", 2, 77, -1, NULL) == EXIST);
    // Directories.
    Fh dir;
    assert(make(root, "dir", 3, 0, -1, &dir) == OK);
    assert(make(root, "dir", 3, 0, -1, NULL) == EXIST);
    assert(make(root, "dir", 0, 0, -1, NULL) == EXIST);
    assert(make(root, "u", 3, 0, -1, NULL) == EXIST);
    Fattr a;
    assert(getattr(&dir, &a) == OK && a.type == 2 && a.mode == 0755);
    assert(lookup(root, "u", 1, &fh) == OK);
    assert(getattr(&fh, &a) == OK && a.type == 1 && a.mode == 0644 &&
           a.nlink == 1 && a.size == 2 && a.fileid == fnv("/u"));
    // A file is not a directory.
    assert(make(&fh, "child", 1, 0, -1, NULL) == NOTDIR);
    assert(lookup(&fh, "child", 5, NULL) == NOTDIR);
    // An unknown createmode is garbage.
    begin(NFS, 3, 8);
    wfh(root);
    wstr("bad");
    w32(3);
    assert(send_call() == 4);
    done();
}

static void test_read_write(const Fh *root)
{
    Fh fh;
    assert(make(root, "rw", 1, 0, -1, &fh) == OK);
    // UNSTABLE stages in the session; DATA_SYNC and FILE_SYNC commit.
    WriteResult w = write_at(&fh, 0, "hello", 5, 0);
    assert(w.status == OK && w.count == 5 && w.committed == 0 &&
           w.verf == VERF && w.size_before == 0 && w.size_after == 5);
    w = write_at(&fh, 5, " world", 6, 1);
    assert(w.status == OK && w.committed == 2 && w.size_after == 11);
    w = write_at(&fh, 0, "J", 1, 2);
    assert(w.status == OK && w.committed == 2 && w.size_after == 11);
    expect_content(&fh, "Jello world");
    // Hole: zero-filled.
    w = write_at(&fh, 13, "!", 1, 2);
    assert(w.status == OK && w.size_after == 14);
    static uint8_t buf[SF_NFS_IO_MAX + 16];
    bool eof = false;
    uint32_t status = 1;
    assert(read_at(&fh, 11, 10, buf, &eof, &status) == 3 && eof &&
           !memcmp(buf, "\0\0!", 3));
    // Partial reads, eof flag, reads past the end.
    assert(read_at(&fh, 0, 4, buf, &eof, &status) == 4 && !eof &&
           !memcmp(buf, "Jell", 4));
    assert(read_at(&fh, 10, 4, buf, &eof, &status) == 4 && eof);
    assert(read_at(&fh, 14, 4, buf, &eof, &status) == 0 && eof && !status);
    assert(read_at(&fh, UINT64_MAX, 4, buf, &eof, &status) == 0 && eof);
    assert(read_at(&fh, 0, 0, buf, &eof, &status) == 0 && !eof);
    // A zero-length write past the end does not extend the file.
    w = write_at(&fh, 100, "", 0, 2);
    assert(w.status == OK && w.count == 0 && w.size_after == 14);
    // The largest inline file one WRITE can carry.
    enum { BIG = SF_INLINE_MAX < SF_NFS_IO_MAX ? SF_INLINE_MAX : SF_NFS_IO_MAX };
    static uint8_t big[BIG];
    for (size_t i = 0; i < sizeof big; i++)
        big[i] = (uint8_t)(i * 7 + 1);
    w = write_at(&fh, 0, big, BIG, 0);
    assert(w.status == OK && w.committed == 0 &&
           w.size_after == BIG);
    assert(read_at(&fh, 0, UINT32_MAX, buf, &eof, &status) == BIG &&
           eof && !memcmp(buf, big, BIG));
    // Past the inline size still works; up to SF_FILE_MAX works sparsely,
    // past it is EFBIG.
    assert(write_at(&fh, SF_INLINE_MAX, "x", 1, 2).status == OK);
    Fh maxfh;
    assert(make(root, "max", 1, 0, -1, &maxfh) == OK);
    assert(write_at(&maxfh, SF_FILE_MAX - 1, "z", 1, 2).status == OK);
    assert(write_at(&maxfh, SF_FILE_MAX, "x", 1, 2).status == FBIG);
    assert(write_at(&maxfh, SF_FILE_MAX - 1, "xy", 2, 2).status == FBIG);
    {
        uint8_t z = 0;
        Fattr fa;
        eof = false;
        assert(read_at(&maxfh, SF_FILE_MAX - 1, 2, &z, &eof, &status) == 1 &&
               z == 'z' && eof);
        assert(getattr(&maxfh, &fa) == OK && fa.size == SF_FILE_MAX);
    }
    assert(write_at(&fh, UINT64_MAX, "x", 1, 2).status == FBIG);
    assert(write_at(&fh, SF_INLINE_MAX - 1, "x", 1, 2).status == OK);
    // Reads shrink to fit the reply buffer.
    begin(NFS, 3, 6);
    wfh(&fh);
    w64(0);
    w32(SF_NFS_IO_MAX);
    assert(run(1001));
    assert(reply_len <= 1001);
    rpos = 24;
    assert(r32() == 0);
    rpost(NULL);
    uint32_t n = r32();
    assert(r32() == 0); // not eof: more remains
    size_t len = 0;
    const uint8_t *data = ropaque(&len);
    assert(n == len && len > 0 && !memcmp(data, big, len));
    done();
    // Directories: no data.
    assert(write_at(root, 0, "x", 1, 2).status == ISDIR);
    assert(read_at(root, 0, 4, buf, &eof, &status) == 0 && status == ISDIR);
    // count must match the data; stable_how must be a known value.
    begin(NFS, 3, 7);
    wfh(&fh);
    w64(0);
    w32(5);
    w32(2);
    wopaque("abc", 3);
    assert(send_call() == 4);
    done();
    begin(NFS, 3, 7);
    wfh(&fh);
    w64(0);
    w32(3);
    w32(3);
    wopaque("abc", 3);
    assert(send_call() == 4);
    done();
    // Data longer than wtmax.
    begin(NFS, 3, 7);
    wfh(&fh);
    w64(0);
    w32(SF_NFS_IO_MAX + 4);
    w32(2);
    w32(SF_NFS_IO_MAX + 4);
    memset(call + call_len, 0, SF_NFS_IO_MAX + 4);
    call_len += SF_NFS_IO_MAX + 4;
    assert(send_call() == 4);
    done();
    // The opaque claims more than the call holds.
    begin(NFS, 3, 7);
    wfh(&fh);
    w64(0);
    w32(8);
    w32(2);
    w32(8);
    w32(0);
    assert(send_call() == 4);
    done();
    // Missing pad bytes after the data.
    begin(NFS, 3, 7);
    wfh(&fh);
    w64(0);
    w32(3);
    w32(2);
    wopaque("abc", 3);
    call_len--;
    assert(send_call() == 4);
    done();
}


static void test_setattr(const Fh *root)
{
    Fh fh;
    assert(make(root, "s", 1, 0, -1, &fh) == OK);
    assert(write_at(&fh, 0, "123456", 6, 2).status == OK);
    assert(setattr_size(&fh, 3, false, 0) == OK);
    expect_content(&fh, "123");
    assert(setattr_size(&fh, 5, false, 0) == OK);
    uint8_t buf[8];
    bool eof = false;
    uint32_t status = 1;
    assert(read_at(&fh, 0, 8, buf, &eof, &status) == 5 &&
           !memcmp(buf, "123\0\0", 5));
    // Mode/uid/gid/time only: accepted, nothing stored.
    Fattr a, b;
    assert(getattr(&fh, &a) == OK);
    assert(setattr_size(&fh, -1, false, 0) == OK);
    assert(getattr(&fh, &b) == OK && b.mode == 0644 && b.mtime == a.mtime);
    // Guard: the ctime the client saw must still be current.
    assert(setattr_size(&fh, 1, true, a.ctime + 1) == NOT_SYNC);
    assert(getattr(&fh, &b) == OK && b.size == 5);
    assert(setattr_size(&fh, 1, true, a.ctime) == OK);
    expect_content(&fh, "1");
    // Two commits in the same second change ctime and the file mtime
    // nanoseconds (from the change stamp), so NFS client caches notice.
    assert(getattr(&fh, &a) == OK);
    assert(write_at(&fh, 0, "2", 1, 2).status == OK);
    assert(getattr(&fh, &b) == OK && b.ctime != a.ctime);
    assert(b.mtime != a.mtime && (b.mtime & 0xffffffffu) != 0);
    assert(setattr_size(&fh, 0, true, a.ctime) == NOT_SYNC);
    expect_content(&fh, "2");
    assert(setattr_size(&fh, SF_FILE_MAX + 1, false, 0) == FBIG);
    assert(setattr_size(root, 0, false, 0) == INVAL);
    // A bad time_how is garbage.
    begin(NFS, 3, 2);
    wfh(&fh);
    w32(0);
    w32(0);
    w32(0);
    w32(0);
    w32(3);
    w32(0);
    w32(0);
    assert(send_call() == 4);
    done();
    // A boolean other than 0 or 1 is garbage.
    begin(NFS, 3, 2);
    wfh(&fh);
    w32(2);
    w32(0);
    w32(0);
    w32(0);
    w32(0);
    w32(0);
    w32(0);
    assert(send_call() == 4);
    done();
}

static void test_mtime(const Fh *root)
{
    // The change stamp moves with every change of a file and of anything
    // under a directory, so client caches notice.
    Fh dir, fh;
    assert(make(root, "m", 3, 0, -1, &dir) == OK);
    Fattr d0, d1, f0, f1;
    assert(getattr(&dir, &d0) == OK);
    assert(make(&dir, "f", 1, 0, -1, &fh) == OK);
    assert(getattr(&dir, &d1) == OK && d1.mtime != d0.mtime);
    assert(getattr(&fh, &f0) == OK);
    struct timespec pause = {1, 0}; // stored mtime has whole seconds
    nanosleep(&pause, NULL);
    assert(write_at(&fh, 0, "a", 1, 2).status == OK);
    assert(getattr(&fh, &f1) == OK && f1.mtime != f0.mtime);
    assert(getattr(&dir, &d0) == OK && d0.mtime != d1.mtime);
    assert(unlink_name(&dir, "f", false) == OK);
    assert(getattr(&dir, &d1) == OK && d1.mtime != d0.mtime);
    // Whole seconds: OpenBSD compares only those.
    assert(!(d1.mtime & 0xffffffffu) && d1.mtime >> 32 != d0.mtime >> 32);
}

static void test_remove_rename(const Fh *root)
{
    Fh dir, sub, fh;
    assert(make(root, "r", 3, 0, -1, &dir) == OK);
    assert(make(&dir, "sub", 3, 0, -1, &sub) == OK);
    assert(make(&sub, "f", 1, 0, -1, &fh) == OK);
    assert(unlink_name(&dir, "sub", false) == ISDIR);
    assert(unlink_name(&dir, "sub", true) == NOTEMPTY);
    assert(unlink_name(&sub, "f", true) == NOTDIR);
    assert(unlink_name(&dir, "nope", false) == NOENT);
    assert(unlink_name(&dir, "nope", true) == NOENT);
    assert(unlink_name(&dir, ".", true) == INVAL);
    assert(unlink_name(&dir, "..", false) == INVAL);
    assert(unlink_name(&fh, "x", false) == NOTDIR);
    // Rename: across directories, onto itself, over a file, refusals.
    assert(write_at(&fh, 0, "data", 4, 2).status == OK);
    assert(rename_name(&sub, "f", &dir, "g") == OK);
    assert(getattr(&fh, NULL) == STALE); // the handle named the old path
    // Error replies still carry the status and both wcc blocks.
    assert(setattr_size(&fh, 1, false, 0) == STALE);
    assert(rename_name(&fh, "x", &dir, "y") == STALE);
    Fh g, h;
    assert(lookup(&dir, "g", 1, &g) == OK);
    expect_content(&g, "data");
    assert(rename_name(&dir, "g", &dir, "g") == OK);
    expect_content(&g, "data");
    assert(make(&dir, "h", 1, 0, -1, &h) == OK);
    assert(rename_name(&dir, "h", &dir, "g") == OK);
    assert(getattr(&g, NULL) == STALE); // replaced target handle
    Fh g2;
    assert(lookup(&dir, "g", 1, &g2) == OK);
    expect_content(&g2, "");
    assert(lookup(&dir, "h", 1, NULL) == NOENT);
    assert(rename_name(&dir, "missing", &dir, "x") == NOENT);
    assert(rename_name(&dir, "g", &dir, "sub") == ISDIR);
    Fh e;
    assert(make(&dir, "empty", 3, 0, -1, &e) == OK);
    assert(rename_name(&dir, "empty", &dir, "g") == NOTDIR);
    assert(make(&sub, "f2", 1, 0, -1, NULL) == OK);
    assert(rename_name(&dir, "empty", &dir, "sub") == NOTEMPTY);
    assert(rename_name(&dir, "sub", &dir, "moved") == XDEV);
    assert(rename_name(&dir, "empty", &e, "inside") == INVAL);
    assert(rename_name(&dir, "empty", &dir, "renamed") == OK);
    assert(lookup(&dir, "renamed", 7, NULL) == OK);
    assert(rename_name(&dir, ".", &dir, "x") == INVAL);
    assert(rename_name(&g2, "x", &dir, "y") == NOTDIR);
    assert(unlink_name(&sub, "f2", false) == OK);
    assert(unlink_name(&dir, "sub", true) == OK);
    assert(unlink_name(&dir, "g", false) == OK);
    assert(unlink_name(&dir, "renamed", true) == OK);
}

static void collect(const Fh *dir, uint32_t count, char names[][32],
                    size_t *total)
{
    Page page;
    uint64_t cookie = 0;
    *total = 0;
    do {
        assert(readdir_page(dir, cookie, count, &page) == OK);
        assert(page.count || page.eof);
        for (size_t i = 0; i < page.count; i++) {
            assert(page.cookies[i] > cookie); // strictly increasing
            cookie = page.cookies[i];
            assert(*total < 64);
            memcpy(names[(*total)++], page.names[i], 32);
        }
    } while (!page.eof);
}

static size_t count_name(char names[][32], size_t total, const char *name)
{
    size_t n = 0;
    for (size_t i = 0; i < total; i++)
        n += !strcmp(names[i], name);
    return n;
}

static void test_readdir(const Fh *root)
{
    Fh dir;
    assert(make(root, "list", 3, 0, -1, &dir) == OK);
    char name[16];
    for (unsigned i = 0; i < 20; i++) {
        snprintf(name, sizeof name, "entry%02u", i);
        assert(make(&dir, name, 1, 0, -1, NULL) == OK);
    }
    assert(make(&dir, "subdir", 3, 0, -1, NULL) == OK);
    static char names[64][32];
    size_t total = 0;
    // Pages of every size, from one entry per reply to all at once.
    for (uint32_t count = 140; count <= 2000; count += 37) {
        collect(&dir, count, names, &total);
        assert(total == 23);
        assert(count_name(names, total, ".") == 1 &&
               count_name(names, total, "..") == 1 &&
               count_name(names, total, "subdir") == 1);
        for (unsigned i = 0; i < 20; i++) {
            snprintf(name, sizeof name, "entry%02u", i);
            assert(count_name(names, total, name) == 1);
        }
    }
    // Too small for one entry.
    Page page;
    assert(readdir_page(&dir, 0, 40, &page) == TOOSMALL);
    // Changes between pages: an unchanged entry is never skipped or
    // repeated; removed ones may vanish, added ones may appear.
    uint64_t cookie = 0;
    total = 0;
    bool changed = false;
    do {
        assert(readdir_page(&dir, cookie, 160, &page) == OK);
        for (size_t i = 0; i < page.count; i++) {
            cookie = page.cookies[i];
            memcpy(names[total++], page.names[i], 32);
        }
        if (!changed && total >= 6) {
            changed = true;
            for (unsigned i = 0; i < 20; i += 3) {
                snprintf(name, sizeof name, "entry%02u", i);
                assert(unlink_name(&dir, name, false) == OK);
            }
            assert(make(&dir, "late", 1, 0, -1, NULL) == OK);
        }
    } while (!page.eof);
    for (unsigned i = 0; i < 20; i++) {
        snprintf(name, sizeof name, "entry%02u", i);
        size_t seen = count_name(names, total, name);
        assert(i % 3 ? seen == 1 : seen <= 1);
    }
    assert(count_name(names, total, "subdir") == 1);
    assert(count_name(names, total, "late") <= 1);
    // A cookie whose entry is gone still resumes in place.
    collect(&dir, 4000, names, &total);
    assert(total == 2 + 20 - 7 + 1 + 1);
    Page first, rest;
    assert(readdir_page(&dir, 0, 4000, &first) == OK && first.count == total);
    size_t cut = 5;
    size_t name_len = strlen(first.names[cut]); // gcc: no %s into name[]
    assert(name_len < sizeof name);
    memcpy(name, first.names[cut], name_len + 1);
    assert(strcmp(name, "."));
    assert(strcmp(name, ".."));
    assert(make(&dir, "zz-new", 1, 0, -1, NULL) == OK);
    assert(unlink_name(&dir, name, !strcmp(name, "subdir")) == OK);
    assert(readdir_page(&dir, first.cookies[cut], 4000, &rest) == OK);
    for (size_t i = cut + 1; i < first.count; i++) {
        bool found = false;
        for (size_t j = 0; j < rest.count; j++)
            found |= !strcmp(rest.names[j], first.names[i]);
        assert(found);
    }
    // READDIRPLUS: attributes and handles agree with GETATTR.
    begin(NFS, 3, 17);
    wfh(&dir);
    w64(0);
    w64(0);
    w32(4000);
    w32(8000);
    send_ok();
    assert(r32() == OK);
    assert(rpost(NULL));
    (void)r64();
    size_t entries = 0;
    static Fh handles[64];
    static uint64_t fileids[64];
    while (r32()) {
        fileids[entries] = r64();
        size_t len = 0;
        (void)ropaque(&len);
        (void)r64();
        Fattr a;
        assert(rpost(&a) && a.fileid == fileids[entries]);
        assert(r32() == 1);
        handles[entries++] = rfh();
    }
    assert(r32() == 1);
    done();
    assert(entries == total);
    for (size_t i = 0; i < entries; i++) {
        Fattr a;
        assert(getattr(&handles[i], &a) == OK && a.fileid == fileids[i]);
    }
    // READDIRPLUS honours maxcount, and resumes from its own cookies.
    begin(NFS, 3, 17);
    wfh(&dir);
    w64(0);
    w64(0);
    w32(4000);
    w32(400);
    send_ok();
    assert(r32() == OK);
    assert(reply_len - 28 <= 400);
    // Not a directory; stale.
    Fh fh;
    assert(lookup(&dir, "late", 4, &fh) == OK);
    assert(readdir_page(&fh, 0, 1000, &page) == NOTDIR);
    assert(unlink_name(&dir, "late", false) == OK);
    assert(readdir_page(&fh, 0, 1000, &page) == STALE);
}

static void test_fs_info(const Fh *root, const char *path)
{
    // Others write to the disk too: repeat until the answer agrees with the
    // system. Same before and after does not prove same in between.
    bool same = false;
    for (unsigned i = 0; i < 1000 && !same; i++) {
#ifndef _WIN32
        struct statvfs vfs;
        assert(statvfs(path, &vfs) == 0);
#endif
        begin(NFS, 3, 18); // FSSTAT
        wfh(root);
        send_ok();
        assert(r32() == OK && rpost(NULL));
        uint64_t tbytes = r64(), fbytes = r64(), abytes = r64();
        uint64_t tfiles = r64(), ffiles = r64(), afiles = r64();
        // No tfiles > 0: FAT and NTFS have no inode count and report 0.
        assert(tbytes > 0 && fbytes <= tbytes && abytes == fbytes &&
               ffiles <= tfiles && afiles == ffiles);
#ifdef _WIN32
        (void)path;
        same = true;
#else
        same = tbytes == (uint64_t)vfs.f_bsize * vfs.f_blocks &&
               fbytes == (uint64_t)vfs.f_bsize * vfs.f_bfree &&
               tfiles == vfs.f_files && ffiles == vfs.f_ffree;
#endif
        (void)r32();
        done();
    }
    assert(same);
    begin(NFS, 3, 19); // FSINFO
    wfh(root);
    send_ok();
    assert(r32() == OK && rpost(NULL));
    assert(r32() == SF_NFS_IO_MAX && r32() == SF_NFS_IO_MAX && r32() &&
           r32() == SF_NFS_IO_MAX && r32() == SF_NFS_IO_MAX &&
           r32() == 4096 && r32()); // wtmult: the client aligns writes to it
    assert(r64() == SF_FILE_MAX); // maxfilesize
    (void)r64();
    assert(r32() == 0x08);
    done();
    begin(NFS, 3, 20); // PATHCONF
    wfh(root);
    send_ok();
    assert(r32() == OK && rpost(NULL));
    assert(r32() == 1 && r32() == 255 && r32() == 1 && r32() == 1 &&
           r32() == 0 && r32() == 1);
    done();
    // ACCESS: directories and files grant what their modes allow.
    Fh fh;
    assert(make(root, "acc", 1, 0, -1, &fh) == OK);
    const Fh *objs[] = {root, &fh};
    uint32_t want[] = {0x1f, 0x0d};
    for (unsigned i = 0; i < 2; i++) {
        begin(NFS, 3, 4);
        wfh(objs[i]);
        w32(0x3f);
        send_ok();
        assert(r32() == OK && rpost(NULL) && r32() == want[i]);
        done();
    }
    // Object types semfs does not have.
    unsigned procs[] = {5, 10, 11, 15};
    for (unsigned i = 0; i < 4; i++) {
        begin(NFS, 3, procs[i]);
        wfh(root);
        send_ok();
        assert(r32() == NOTSUPP);
        if (procs[i] == 5 || procs[i] == 15)
            assert(r32() == 0);
        if (procs[i] != 5)
            assert(r32() == 0 && r32() == 0);
        done();
    }
    // Stale handles on the attribute procedures.
    assert(unlink_name(root, "acc", false) == OK);
    for (unsigned proc = 18; proc <= 20; proc++) {
        begin(NFS, 3, proc);
        wfh(&fh);
        send_ok();
        assert(r32() == STALE && r32() == 0);
        done();
    }
    begin(NFS, 3, 4);
    wfh(&fh);
    w32(1);
    send_ok();
    assert(r32() == STALE && r32() == 0);
    done();
}

static void drain(int fd)
{
    uint8_t sink[4096];
    while (read(fd, sink, sizeof sink) > 0) {
    }
}

static uint32_t commit(const Fh *fh)
{
    begin(NFS, 3, 21);
    wfh(fh);
    w64(0);
    w32(0);
    send_ok();
    uint32_t status = r32();
    rwcc(NULL, NULL);
    if (!status)
        assert(r64() == VERF);
    done();
    return status;
}

static void test_commit(const Fh *root)
{
    Fh fh;
    assert(make(root, "c", 1, 0, -1, &fh) == OK);
    assert(commit(&fh) == OK);
    assert(commit(root) == OK);
    // fsync failing must fail COMMIT and durable WRITEs: no reply may claim
    // data is on disk when it is not. A pipe takes the records but refuses
    // fsync. UNSTABLE stages without touching the WAL and replies UNSTABLE.
    int fds[2];
    assert(pipe(fds) == 0);
    assert(fcntl(fds[0], F_SETFL, O_NONBLOCK) == 0);
    SfWal before = wal;
    wal.fd = fds[1];
    if (!fsync(fds[1])) // Cygwin 2.5: use a closed fd, which refuses both
        assert(close(fds[1]) == 0);
    assert(commit(&fh) == IO);
    WriteResult w = write_at(&fh, 0, "x", 1, 0);
    assert(w.status == OK && w.committed == 0);
    for (uint32_t stable = 1; stable <= 2; stable++) {
        w = write_at(&fh, 0, "x", 1, stable);
        assert(w.status == IO);
    }
    drain(fds[0]);
    close(wal.fd);
    wal = before;
    assert(sf_index_load(&index_store, &wal));
    close(fds[0]);
}

// Deterministic fuzz: valid calls of every procedure, then truncated,
// extended and byte-changed copies. Must never crash (ASan/UBSan builds).
static uint64_t rng = UINT64_C(0x9e3779b97f4a7c15);

static uint32_t next_rand(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return (uint32_t)(rng >> 16);
}

static void test_fuzz(const Fh *root, unsigned rounds)
{
    static uint8_t corpus[32][512];
    static size_t corpus_len[32];
    unsigned n = 0;
    Fh fh;
    assert(make(root, "fz", 0, 0, -1, &fh) == OK);
    for (uint32_t proc = 0; proc <= 22; proc++) {
        bool named = proc == 3 || proc == 8 || proc == 9 || proc == 12 ||
                     proc == 13 || proc == 14;
        begin(NFS, 3, proc);
        wfh(named || proc == 16 || proc == 17 ? root : &fh);
        if (named)
            wstr(proc == 8 || proc == 9 ? "fn" : "fz");
        if (proc == 2 || proc == 8 || proc == 9) {
            if (proc == 8)
                w32(0);
            for (unsigned i = 0; i < 6; i++)
                w32(i == 3 ? 1 : 0);
            w64(1);
            w32(0);
            w32(0);
            if (proc == 2)
                w32(0);
        }
        if (proc == 4)
            w32(0x3f);
        if (proc == 6 || proc == 7 || proc == 21) {
            w64(0);
            w32(4);
        }
        if (proc == 7) {
            w32(0);
            wopaque("data", 4);
        }
        if (proc == 14) {
            wfh(root);
            wstr("fy");
        }
        if (proc == 16 || proc == 17) {
            w64(0);
            w64(0);
            w32(512);
            if (proc == 17)
                w32(512);
        }
        memcpy(corpus[n], call, call_len);
        corpus_len[n++] = call_len;
    }
    begin(MNT, 3, 1);
    wstr("/");
    memcpy(corpus[n], call, call_len);
    corpus_len[n++] = call_len;
    begin(PMAP, 2, 3);
    w32(NFS);
    w32(3);
    w32(6);
    w32(0);
    memcpy(corpus[n], call, call_len);
    corpus_len[n++] = call_len;
    // Writes during the fuzz go to /dev/null: fast, and nothing is kept.
    SfWal before = wal;
    wal.fd = open("/dev/null", O_WRONLY);
    assert(wal.fd >= 0);
    static const uint32_t edge[] = {0, 1, 3, 4, 64, 65, 255, 256, 400,
                                    401, 0x7fffffff, 0xffffffff};
    unsigned answered = 0, accepted = 0;
    for (unsigned round = 0; round < rounds; round++) {
        unsigned pick = next_rand() % n;
        call_len = corpus_len[pick];
        memcpy(call, corpus[pick], call_len);
        unsigned edits = 1 + next_rand() % 4;
        for (unsigned e = 0; e < edits; e++) {
            switch (next_rand() % 5) {
            case 0: // truncate
                call_len = next_rand() % (call_len + 1);
                break;
            case 1: // extend with noise
                for (unsigned i = next_rand() % 16; i && call_len < 600; i--)
                    call[call_len++] = (uint8_t)next_rand();
                break;
            case 2: // change one byte
                if (call_len)
                    call[next_rand() % call_len] ^= (uint8_t)(1 + next_rand() % 255);
                break;
            case 3: // one word to an edge value
                if (call_len >= 4) {
                    size_t at = (next_rand() % (call_len / 4)) * 4;
                    uint32_t v = edge[next_rand() % 12];
                    call[at] = (uint8_t)(v >> 24);
                    call[at + 1] = (uint8_t)(v >> 16);
                    call[at + 2] = (uint8_t)(v >> 8);
                    call[at + 3] = (uint8_t)v;
                }
                break;
            default: // cut a few bytes off the end
                if (call_len)
                    call_len -= next_rand() % (call_len < 8 ? call_len : 8);
                break;
            }
        }
        size_t capacity = next_rand() % 8 ? sizeof reply
                                          : next_rand() % sizeof reply;
        reply_len = 0;
        if (sf_nfs_handle(&nfs, call, call_len, reply, capacity, &reply_len)) {
            assert(reply_len <= capacity && reply_len >= 20);
            answered++;
            // Reached a procedure and got a result body.
            accepted += reply_len > 28 && !reply[8 + 3] && !reply[20 + 3];
        }
    }
    printf("test_nfs: fuzz %u calls, %u answered, %u with results\n", rounds,
           answered, accepted);
    assert(accepted > rounds / 10);
    close(wal.fd);
    wal = before; // the real log and index are unchanged by the fuzz writes
    assert(sf_index_load(&index_store, &wal));
}

// REMOVE of a file with v2 history and a v3 write must delete it and replay.
static void test_remove_v2_history(const Fh *root, const char *wal_path)
{
    char scratch[64];
    snprintf(scratch, sizeof scratch, "/tmp/semfs-nfs-peer-XXXXXX");
    int fd = mkstemp(scratch);
    assert(fd >= 0 && close(fd) == 0 && unlink(scratch) == 0);
    SfWal peer;
    assert(sf_wal_open(&peer, scratch, true, true));
    uint8_t key[SF_WAL_KEY_MAX];
    size_t plen = strlen("/legacy");
    key[0] = 'p';
    memcpy(key + 1, "/legacy", plen);
    SfStamp stamp = {78, 1, 1};
    assert(sf_wal_append_stamped(&peer, &stamp, SF_WAL_PUT, key, plen + 1,
                                 "old", 3, NULL));
    static uint8_t record[SF_WAL_RECORD_MAX];
    size_t rlen = 0;
    assert(sf_wal_read(&peer, 1, record, sizeof record, &rlen));
    assert(sf_index_commit_remote(&index_store, &wal, record, rlen) ==
           SF_INDEX_REMOTE_APPLIED);
    assert(sf_wal_close(&peer) && unlink(scratch) == 0);
    Fh fh;
    assert(lookup(root, "legacy", 6, &fh) == OK);
    WriteResult w = write_at(&fh, 0, "new", 3, 2);
    assert(w.status == OK && w.committed == 2);
    assert(unlink_name(root, "legacy", false) == OK);
    assert(lookup(root, "legacy", 6, NULL) == NOENT);
    assert(sf_wal_close(&wal));
    assert(sf_wal_open(&wal, wal_path, false, true));
    assert(sf_index_load(&index_store, &wal));
    assert(lookup(root, "legacy", 6, NULL) == NOENT);
}

// A change stamp past 2^32 (a peer's lamport clock can get there) keeps its
// low 32 bits as the seconds of mtime/ctime; the guard of SETATTR must match.
static void test_big_stamp(const Fh *root)
{
    char tmp[] = "/tmp/semfs-nfs-stamp-XXXXXX";
    int fd = mkstemp(tmp);
    assert(fd >= 0 && close(fd) == 0 && unlink(tmp) == 0);
    SfWal peer;
    assert(sf_wal_open(&peer, tmp, true, true));
    SfStamp stamp = {77, 1, (UINT64_C(1) << 32) + 7};
    assert(sf_wal_append_stamped(&peer, &stamp, SF_WAL_PUT, "p/stamped", 9,
                                 "s", 1, NULL));
    static uint8_t record[SF_WAL_RECORD_MAX];
    size_t len = 0;
    assert(sf_wal_read(&peer, 1, record, sizeof record, &len));
    assert(sf_index_commit_remote(&index_store, &wal, record, len) ==
           SF_INDEX_REMOTE_APPLIED);
    assert(sf_wal_close(&peer) && unlink(tmp) == 0);
    Fh fh;
    Fattr a;
    assert(lookup(root, "stamped", 7, &fh) == OK && getattr(&fh, &a) == OK);
    assert(a.mtime == (UINT64_C(7) << 32 | 7));
    assert(setattr_size(&fh, 0, true, a.ctime) == OK);
}

int main(int argc, char **argv)
{
    unsigned rounds = argc > 1 ? (unsigned)strtoul(argv[1], NULL, 10) : 500000;
    char tmp[] = "/tmp/semfs-nfs-XXXXXX";
    int fd = mkstemp(tmp);
    assert(fd >= 0 && close(fd) == 0 && unlink(tmp) == 0);
    assert(sf_wal_open(&wal, tmp, true, true));
    assert(sf_index_load(&index_store, &wal));
    assert(!sf_nfs_init(NULL, &wal, &index_store, tmp, VERF, 501, 20, 20490));
    assert(sf_nfs_init(&nfs, &wal, &index_store, tmp, VERF, 501, 20, 20490));
    assert(!sf_nfs_handle(NULL, call, 0, reply, sizeof reply, &reply_len));

    test_rpc();
    test_mount_portmap();
    Fh root = mount_path("/", 0);
    test_handles(&root);
    test_long_conflict_handle(&root);
    test_names(&root);
    test_create_modes(&root);
    test_read_write(&root);
    test_setattr(&root);
    test_mtime(&root);
    test_remove_rename(&root);
    test_readdir(&root);
    test_fs_info(&root, tmp);

    // Handles and data survive a reopen: the WAL is the only store.
    assert(sf_wal_close(&wal));
    assert(sf_wal_open(&wal, tmp, false, true));
    assert(sf_index_load(&index_store, &wal));
    Fh fh;
    assert(lookup(&root, "rw", 2, &fh) == OK);
    Fattr a;
    assert(getattr(&fh, &a) == OK && a.size == SF_INLINE_MAX + 1);

    test_remove_v2_history(&root, tmp);
    test_commit(&root);
    test_fuzz(&root, rounds);
    test_big_stamp(&root);
    // A full index is "no space", not an I/O error.
    uint64_t cap = index_store.mem_cap;
    index_store.mem_cap = index_store.mem_used;
    uint32_t status = OK;
    for (unsigned i = 0; i < 4096 && status == OK; i++) {
        char name[16];
        snprintf(name, sizeof name, "full%u", i);
        Fh made;
        status = make(&root, name, 1, 0, -1, &made);
    }
    assert(status == 28); // NFS3ERR_NOSPC
    index_store.mem_cap = cap;
    assert(sf_wal_close(&wal));
    assert(unlink(tmp) == 0);
    puts("test_nfs: ok");
    return 0;
}
