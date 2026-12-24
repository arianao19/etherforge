#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700 // glibc < 2.12 shows pread/mkstemp only with XSI
#include "p9.h"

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

static SfP9Session session;
static uint8_t request[SF_P9_MAX_MSG];
static uint8_t response[SF_P9_MAX_MSG];

static uint16_t le16_test(const uint8_t *p)
{
    return (uint16_t)(p[0] | (uint16_t)p[1] << 8);
}

static uint32_t le32_test(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 |
           (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void put16(uint8_t *p, uint16_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
}

static void put32(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
    p[2] = (uint8_t)(value >> 16);
    p[3] = (uint8_t)(value >> 24);
}

static void put64(uint8_t *p, uint64_t value)
{
    put32(p, (uint32_t)value);
    put32(p + 4, (uint32_t)(value >> 32));
}

static void w16(size_t *pos, uint16_t value)
{
    put16(request + *pos, value);
    *pos += 2;
}

static void w32(size_t *pos, uint32_t value)
{
    put32(request + *pos, value);
    *pos += 4;
}

static void w64(size_t *pos, uint64_t value)
{
    put64(request + *pos, value);
    *pos += 8;
}

static void wstr(size_t *pos, const char *text)
{
    size_t len = strlen(text);
    w16(pos, (uint16_t)len);
    memcpy(request + *pos, text, len);
    *pos += len;
}

static size_t frame_begin(uint8_t type, uint16_t tag)
{
    memset(request, 0, sizeof request);
    request[4] = type;
    put16(request + 5, tag);
    return 7;
}

static size_t frame_end(size_t pos)
{
    put32(request, (uint32_t)pos);
    return pos;
}

static size_t exchange_on(SfP9Session *target, size_t req_len,
                          uint8_t expected_type, uint16_t tag)
{
    size_t out_len = 0;
    assert(sf_p9_handle(target, request, req_len, response,
                        sizeof response, &out_len));
    assert(out_len >= 7 && le32_test(response) == out_len);
    assert(response[4] == expected_type && le16_test(response + 5) == tag);
    return out_len;
}

static size_t exchange(size_t req_len, uint8_t expected_type, uint16_t tag)
{
    return exchange_on(&session, req_len, expected_type, tag);
}

static uint16_t r16(size_t *pos)
{
    uint16_t value = le16_test(response + *pos);
    *pos += 2;
    return value;
}

static uint32_t r32(size_t *pos)
{
    uint32_t value = le32_test(response + *pos);
    *pos += 4;
    return value;
}

static const uint8_t *rstring(size_t *pos, size_t *len)
{
    *len = r16(pos);
    const uint8_t *text = response + *pos;
    *pos += *len;
    return text;
}

static void expect_name(const uint8_t *text, size_t len, const char *name)
{
    assert(len == strlen(name) && !memcmp(text, name, len));
}

static void send_version(void)
{
    size_t pos = frame_begin(SF_P9_TVERSION, SF_P9_NOTAG);
    w32(&pos, 8192);
    wstr(&pos, "9P2000");
    size_t len = exchange(frame_end(pos), SF_P9_RVERSION, SF_P9_NOTAG);
    pos = 7;
    assert(r32(&pos) == 8192);
    size_t slen = 0;
    const uint8_t *version = rstring(&pos, &slen);
    expect_name(version, slen, "9P2000");
    assert(pos == len);
}

static void attach_fid(uint32_t fid)
{
    size_t pos = frame_begin(SF_P9_TATTACH, 1);
    w32(&pos, fid);
    w32(&pos, SF_P9_NOFID);
    wstr(&pos, "semfs");
    wstr(&pos, "");
    size_t len = exchange(frame_end(pos), SF_P9_RATTACH, 1);
    assert(len == 7 + 13);
    assert(response[7] == 0x80);
    // qid version 0 and path = 64-bit FNV-1a of "/" (Python), all 8 bytes:
    // clients key their inode cache on it.
    assert(le32_test(response + 8) == 0 &&
           le32_test(response + 12) == UINT32_C(0x73cd3d44) &&
           le32_test(response + 16) == UINT32_C(0x44bd54d4));
}

static void walk(uint32_t fid, uint32_t newfid, const char **names,
                 size_t count, uint16_t expected_qids, uint16_t tag)
{
    size_t pos = frame_begin(SF_P9_TWALK, tag);
    w32(&pos, fid);
    w32(&pos, newfid);
    w16(&pos, (uint16_t)count);
    for (size_t i = 0; i < count; i++)
        wstr(&pos, names[i]);
    if (count && !expected_qids) { // walk(5): first name failing is Rerror
        exchange(frame_end(pos), SF_P9_RERROR, tag);
        return;
    }
    size_t len = exchange(frame_end(pos), SF_P9_RWALK, tag);
    assert(le16_test(response + 7) == expected_qids);
    assert(len == 7 + 2 + 13 * (size_t)expected_qids);
    if (expected_qids)
        assert(response[9] == (names[0][0] == 'd' ? 0x80 : 0));
}

static void open_fid(uint32_t fid, uint8_t mode, bool ok)
{
    size_t pos = frame_begin(SF_P9_TOPEN, 2);
    w32(&pos, fid);
    request[pos++] = mode;
    if (ok) {
        size_t len = exchange(frame_end(pos), SF_P9_ROPEN, 2);
        assert(len == 7 + 13 + 4);
        assert(le32_test(response + 20) == 0); // iounit 0: client picks msize
    } else {
        exchange(frame_end(pos), SF_P9_RERROR, 2);
    }
}

static void parse_stat(const uint8_t *data, size_t len, const char *name,
                       bool is_dir, uint64_t length, uint32_t mode_mask)
{
    assert(len >= 2 && le16_test(data) == len - 2);
    assert(le16_test(data + 2) == 0 && le32_test(data + 4) == 0);
    assert(data[8] == (is_dir ? 0x80 : 0));
    assert(le32_test(data + 21) == mode_mask);
    uint64_t file_len = (uint64_t)le32_test(data + 33) |
                        (uint64_t)le32_test(data + 37) << 32;
    assert(file_len == length);
    assert(le16_test(data + 41) == strlen(name));
    assert(!memcmp(data + 43, name, strlen(name)));
    size_t pos = 43 + strlen(name);
    size_t slen = le16_test(data + pos);
    pos += 2;
    assert(slen == 5 && !memcmp(data + pos, "semfs", 5));
    pos += slen;
    assert(le16_test(data + pos) == 5);
    pos += 7;
    assert(le16_test(data + pos) == 5);
    assert(pos + 7 == len);
}

static void stat_fid(uint32_t fid, const char *name, bool is_dir,
                     uint64_t length, uint32_t mode_mask, uint16_t tag)
{
    size_t pos = frame_begin(SF_P9_TSTAT, tag);
    w32(&pos, fid);
    size_t len = exchange(frame_end(pos), SF_P9_RSTAT, tag);
    // Rstat is nstat[2] stat[nstat], and stat starts with its own size[2].
    assert(len >= 9 && le16_test(response + 7) == len - 9);
    parse_stat(response + 9, len - 9, name, is_dir, length, mode_mask);
}

static void read_fid(uint32_t fid, uint64_t offset, uint32_t count,
                     const uint8_t **data, size_t *len_out, uint16_t tag)
{
    size_t pos = frame_begin(SF_P9_TREAD, tag);
    w32(&pos, fid);
    w64(&pos, offset);
    w32(&pos, count);
    size_t len = exchange(frame_end(pos), SF_P9_RREAD, tag);
    pos = 7;
    *len_out = r32(&pos);
    *data = response + pos;
    assert(pos + *len_out == len);
}

static void read_error(uint32_t fid, uint64_t offset, uint32_t count,
                       uint16_t tag)
{
    size_t pos = frame_begin(SF_P9_TREAD, tag);
    w32(&pos, fid);
    w64(&pos, offset);
    w32(&pos, count);
    exchange(frame_end(pos), SF_P9_RERROR, tag);
}

static void write_fid(uint32_t fid, uint64_t offset, const void *data,
                      uint32_t count, bool ok, uint16_t tag)
{
    size_t pos = frame_begin(SF_P9_TWRITE, tag);
    w32(&pos, fid);
    w64(&pos, offset);
    w32(&pos, count);
    memcpy(request + pos, data, count);
    pos += count;
    exchange(frame_end(pos), ok ? SF_P9_RWRITE : SF_P9_RERROR, tag);
}

static void wstat_fid(uint32_t fid, const char *name, uint64_t length,
                      bool ok, uint16_t tag)
{
    size_t pos = frame_begin(SF_P9_TWSTAT, tag);
    w32(&pos, fid);
    size_t n = pos;
    w16(&pos, 0);
    size_t start = pos;
    w16(&pos, 0);
    memset(request + pos, 0xff, 31); // type dev qid mode atime mtime: don't touch
    pos += 31;
    w64(&pos, length);
    wstr(&pos, name);
    wstr(&pos, "");
    wstr(&pos, "");
    wstr(&pos, "");
    put16(request + n, (uint16_t)(pos - start));
    put16(request + start, (uint16_t)(pos - start - 2));
    exchange(frame_end(pos), ok ? SF_P9_RWSTAT : SF_P9_RERROR, tag);
}

// Walks fid 30 to one or two names, renames it through wstat, clunks it.
// error: the expected Rerror text, or NULL for success.
static void rename_case(const char *a, const char *b, const char *name,
                        uint64_t length, const char *error)
{
    const char *names[2] = {a, b};
    walk(1, 30, names, b ? 2 : 1, b ? 2 : 1, 90);
    wstat_fid(30, name, length, !error, 91);
    if (error) {
        size_t pos = 7, len = 0;
        const uint8_t *text = rstring(&pos, &len);
        expect_name(text, len, error);
    }
    size_t pos = frame_begin(SF_P9_TCLUNK, 92);
    w32(&pos, 30);
    exchange(frame_end(pos), SF_P9_RCLUNK, 92);
}

static bool value_is(const char *path, const char *text)
{
    const uint8_t *value = NULL;
    size_t len = 0;
    return sf_index_lookup(session.index, path, &value, &len) &&
           len == strlen(text) && !memcmp(value, text, len);
}

static void create_fid(uint32_t fid, const char *name, uint32_t perm,
                       uint8_t mode, bool ok, uint16_t tag)
{
    size_t pos = frame_begin(SF_P9_TCREATE, tag);
    w32(&pos, fid);
    wstr(&pos, name);
    w32(&pos, perm);
    request[pos++] = mode;
    size_t len = exchange(frame_end(pos), ok ? SF_P9_RCREATE : SF_P9_RERROR,
                          tag);
    if (ok)
        assert(len == 7 + 13 + 4 &&
               response[7] == (perm & 0x80000000u ? 0x80 : 0));
}

static void remove_fid(uint32_t fid, bool ok, uint16_t tag)
{
    size_t pos = frame_begin(SF_P9_TREMOVE, tag);
    w32(&pos, fid);
    exchange(frame_end(pos), ok ? SF_P9_RREMOVE : SF_P9_RERROR, tag);
}

static void wstat_mode(uint32_t fid, uint32_t mode, bool ok, uint16_t tag)
{
    size_t pos = frame_begin(SF_P9_TWSTAT, tag);
    w32(&pos, fid);
    size_t n = pos;
    w16(&pos, 0);
    size_t start = pos;
    w16(&pos, 0);
    memset(request + pos, 0xff, 19); // type dev qid
    pos += 19;
    w32(&pos, mode);
    memset(request + pos, 0xff, 16); // atime mtime length: don't touch
    pos += 16;
    for (int i = 0; i < 4; i++)
        wstr(&pos, "");
    put16(request + n, (uint16_t)(pos - start));
    put16(request + start, (uint16_t)(pos - start - 2));
    exchange(frame_end(pos), ok ? SF_P9_RWSTAT : SF_P9_RERROR, tag);
}

static void clunk(uint32_t fid, uint16_t tag)
{
    size_t pos = frame_begin(SF_P9_TCLUNK, tag);
    w32(&pos, fid);
    exchange(frame_end(pos), SF_P9_RCLUNK, tag);
}

static void give_status(void *ctx, char *text, size_t cap)
{
    snprintf(text, cap, "%s", (const char *)ctx);
}

// Malformed requests, names and sizes at their limits, on an attached fid 1.
static void test_request_edges(void)
{
    size_t out_len = 0, pos = 0;
    bool is_dir = false;
    // Bad arguments are refused, not answered.
    pos = frame_end(frame_begin(SF_P9_TFLUSH, 70) + 2);
    assert(!sf_p9_handle(NULL, request, pos, response, sizeof response,
                         &out_len));
    assert(!sf_p9_handle(&session, request, 6, response, sizeof response,
                         &out_len));
    assert(!sf_p9_handle(&session, request, pos, response, 6, &out_len));
    // aname "/" names the root like the empty aname.
    pos = frame_begin(SF_P9_TATTACH, 71);
    w32(&pos, 40);
    w32(&pos, SF_P9_NOFID);
    wstr(&pos, "semfs");
    wstr(&pos, "/");
    exchange(frame_end(pos), SF_P9_RATTACH, 71);
    // aname "status" names one read-only file, where the daemon offers it.
    for (unsigned i = 0; i < 2; i++) {
        pos = frame_begin(SF_P9_TATTACH, 71);
        w32(&pos, 50);
        w32(&pos, SF_P9_NOFID);
        wstr(&pos, "semfs");
        wstr(&pos, "status");
        exchange(frame_end(pos), i ? SF_P9_RATTACH : SF_P9_RERROR, 71);
        session.status = give_status;
        session.status_ctx = "ok\n";
    }
    read_error(50, 0, 1, 71); // not open yet
    for (unsigned mode = 1; mode < 256; mode++) {
        pos = frame_begin(SF_P9_TOPEN, 71);
        w32(&pos, 50);
        request[pos++] = (uint8_t)mode;
        exchange(frame_end(pos), SF_P9_RERROR, 71);
    }
    pos = frame_begin(SF_P9_TOPEN, 71);
    w32(&pos, 50);
    request[pos++] = 0;
    exchange(frame_end(pos), SF_P9_ROPEN, 71);
    static const struct {
        uint64_t offset;
        uint32_t count, want;
    } reads[] = {{0, 100, 3}, {1, 1, 1}, {3, 9, 0}, {UINT64_MAX, 9, 0},
                 {0, UINT32_MAX, 3}};
    for (unsigned i = 0; i < sizeof reads / sizeof reads[0]; i++) {
        pos = frame_begin(SF_P9_TREAD, 71);
        w32(&pos, 50);
        w64(&pos, reads[i].offset);
        w32(&pos, reads[i].count);
        out_len = exchange(frame_end(pos), SF_P9_RREAD, 71);
        assert(out_len == 11 + reads[i].want);
        assert(!memcmp(response + 11, &"ok\n"[i == 1], reads[i].want));
    }
    // Nothing else works on it, and it touches no file.
    static const uint8_t others[] = {SF_P9_TWRITE, SF_P9_TSTAT, SF_P9_TCREATE,
                                     SF_P9_TWSTAT, SF_P9_TWALK};
    for (unsigned i = 0; i < sizeof others; i++) {
        pos = frame_begin(others[i], 71);
        w32(&pos, 50);
        memset(request + pos, 0, 64);
        exchange(frame_end(pos + 64), SF_P9_RERROR, 71);
    }
    pos = frame_begin(SF_P9_TREMOVE, 71);
    w32(&pos, 50);
    exchange(frame_end(pos), SF_P9_RERROR, 71); // clunks the fid all the same
    // Topen without its mode byte is malformed.
    const char *readme_path[] = {"docs", "readme"};
    walk(1, 41, readme_path, 2, 2, 72);
    pos = frame_begin(SF_P9_TOPEN, 73);
    w32(&pos, 41);
    exchange(frame_end(pos), SF_P9_RERROR, 73);
    read_error(41, 0, 1, 73); // walked, never opened: no Tread
    // A reply that does not fit the caller's buffer fails the call.
    pos = frame_begin(SF_P9_TOPEN, 74);
    w32(&pos, 41);
    request[pos++] = 0;
    assert(!sf_p9_handle(&session, request, frame_end(pos), response,
                         7 + 13, &out_len));
    // Tcreate needs a directory fid; a file fid is refused.
    walk(1, 42, readme_path, 2, 2, 75);
    create_fid(42, "x", 0644, 1, false, 75);
    assert(!sf_index_exists(session.index, "/docs/readme/x", &is_dir));
    // chmod +x on a file is not a type change (mode bit 0 is not DMDIR).
    wstat_mode(42, 0755, true, 76);
    wstat_mode(42, UINT32_C(0x80000000) | 0755, false, 76);
    // A name with a NUL inside is invalid, not cut at the NUL.
    pos = frame_begin(SF_P9_TWALK, 77);
    w32(&pos, 1);
    w32(&pos, 43);
    w16(&pos, 1);
    w16(&pos, 6);
    memcpy(request + pos, "docs\0x", 6);
    pos += 6;
    exchange(frame_end(pos), SF_P9_RERROR, 77);
    // Only "." and ".." are reserved; "a." and ".a" are ordinary names.
    walk(1, 44, NULL, 0, 0, 78);
    create_fid(44, "a.", 0644, 1, true, 78);
    walk(1, 45, NULL, 0, 0, 79);
    create_fid(45, ".a", 0644, 1, true, 79);
    assert(sf_index_exists(session.index, "/a.", &is_dir) &&
           sf_index_exists(session.index, "/.a", &is_dir));
    // Renaming a fid to a shorter path, then creating under it, must leave a
    // clean path (no tail of the old, longer name).
    walk(1, 46, NULL, 0, 0, 80);
    create_fid(46, "dlongname", UINT32_C(0x80000000) | 0755, 0, true, 80);
    clunk(46, 80);
    const char *long_dir[] = {"dlongname"};
    walk(1, 46, long_dir, 1, 1, 81);
    wstat_fid(46, "d", UINT64_MAX, true, 81);
    create_fid(46, "x", 0644, 1, true, 82);
    write_fid(46, 0, "abc", 3, true, 82);
    assert(value_is("/d/x", "abc"));
    // Paths at SF_P9_PATH_MAX - 1 bytes are valid for create, walk and
    // rename; one byte more is refused.
    static char dir[SF_P9_PATH_MAX], name[SF_P9_NAME_MAX + 1];
    memset(name, 'd', SF_P9_NAME_MAX);
    for (int i = 0; i < 3; i++) {
        size_t at = strlen(dir);
        snprintf(dir + at, sizeof dir - at, "/%s", name);
        assert(sf_index_create(session.index, session.wal, dir, true, NULL));
    }
    const char *deep[] = {name, name, name};
    walk(1, 47, deep, 3, 3, 83);
    walk(47, 48, NULL, 0, 0, 83);
    walk(47, 49, NULL, 0, 0, 83);
    static char last[SF_P9_NAME_MAX + 1];
    memset(last, 'L', SF_P9_PATH_MAX - 2 - strlen(dir));
    create_fid(47, last, 0644, 1, true, 83);
    const char *long_name[] = {last};
    walk(48, 48, long_name, 1, 1, 84);
    last[0] = 'M';
    wstat_fid(47, last, UINT64_MAX, true, 85);
    last[SF_P9_PATH_MAX - 2 - strlen(dir)] = 'L';
    walk(49, 49, long_name, 1, 0, 86);
    create_fid(49, last, 0644, 1, false, 86);
    clunk(49, 87);
    for (uint32_t fid = 40; fid <= 48; fid++)
        if (fid != 43)
            clunk(fid, 87);
}

// Twstat/Topen, walk and rename edge cases on held fids.
static void test_sequences(void)
{
    bool is_dir = false;
    const uint8_t *value = NULL;
    size_t vlen = 0;

    // A truncate staged through Twstat survives an ordinary Topen so the
    // successful Tclunk commits it.
    assert(sf_index_write(session.index, session.wal, "/seqtrunc", 0,
                          "hello", 5, NULL));
    const char *trunc_path[] = {"seqtrunc"};
    walk(1, 50, trunc_path, 1, 1, 300);
    wstat_fid(50, "", 2, true, 301);
    assert(sf_index_lookup(session.index, "/seqtrunc", &value, &vlen) &&
           vlen == 2 && !memcmp(value, "he", 2));
    open_fid(50, 0, true);
    clunk(50, 302);
    assert(!sf_index_session_dirty(session.index, "/seqtrunc"));
    assert(sf_index_lookup(session.index, "/seqtrunc", &value, &vlen) &&
           vlen == 2 && !memcmp(value, "he", 2));
    // Truncating to the current size is a no-op, not a commit point.
    assert(sf_index_write(session.index, session.wal, "/seqsame", 0,
                          "hello", 5, NULL));
    const char *same_path[] = {"seqsame"};
    walk(1, 50, same_path, 1, 1, 340);
    wstat_fid(50, "", 5, true, 341);
    assert(!sf_index_session_dirty(session.index, "/seqsame"));
    clunk(50, 342);
    assert(!sf_index_session_dirty(session.index, "/seqsame"));
    assert(value_is("/seqsame", "hello"));
    // Walking an open fid is refused, both in place and onto a new fid.
    assert(sf_index_write(session.index, session.wal, "/seqwalk1", 0,
                          "one", 3, NULL));
    assert(sf_index_write(session.index, session.wal, "/seqwalk2", 0,
                          "two", 3, NULL));
    const char *walk1[] = {"seqwalk1"}, *walk2[] = {"seqwalk2"};
    walk(1, 51, walk1, 1, 1, 303);
    open_fid(51, 1, true);
    write_fid(51, 0, "X", 1, true, 304);
    walk(51, 51, walk2, 1, 0, 305);
    walk(51, 52, walk2, 1, 0, 306);
    clunk(51, 307);
    assert(value_is("/seqwalk1", "Xne"));
    assert(value_is("/seqwalk2", "two"));

    // Rename retargets other fids on the source and invalidates fids on the
    // displaced target.
    assert(sf_index_write(session.index, session.wal, "/seqsrc", 0, "old",
                          3, NULL));
    const char *src_path[] = {"seqsrc"};
    walk(1, 53, src_path, 1, 1, 310);
    open_fid(53, 1, true);
    walk(1, 54, src_path, 1, 1, 311);
    wstat_fid(54, "/seqdst", UINT64_MAX, true, 312);
    assert(sf_index_write(session.index, session.wal, "/seqsrc", 0, "NEW",
                          3, NULL));
    write_fid(53, 0, "ZZ", 2, true, 313);
    clunk(53, 314);
    clunk(54, 315);
    assert(value_is("/seqdst", "ZZd"));
    assert(value_is("/seqsrc", "NEW"));

    assert(sf_index_write(session.index, session.wal, "/seqtgt", 0, "TGT",
                          3, NULL));
    assert(sf_index_write(session.index, session.wal, "/seqs2", 0, "S2",
                          2, NULL));
    const char *tgt_path[] = {"seqtgt"}, *s2_path[] = {"seqs2"};
    walk(1, 55, tgt_path, 1, 1, 320);
    open_fid(55, 1, true);
    walk(1, 56, s2_path, 1, 1, 321);
    wstat_fid(56, "/seqtgt", UINT64_MAX, true, 322);
    write_fid(55, 0, "XX", 2, false, 323);
    assert(value_is("/seqtgt", "S2"));
    clunk(55, 324);
    clunk(56, 325);

    // A zero-length write past EOF returns success and leaves the size as is.
    assert(sf_index_write(session.index, session.wal, "/seqzero", 0, "abc",
                          3, NULL));
    const char *zero_path[] = {"seqzero"};
    walk(1, 57, zero_path, 1, 1, 330);
    open_fid(57, 1, true);
    write_fid(57, 1000000, "", 0, true, 331);
    stat_fid(57, "seqzero", false, 3, 0644u, 332);
    assert(value_is("/seqzero", "abc"));
    clunk(57, 333);

    assert(!sf_index_exists(session.index, "/seqmissing", &is_dir));
}

static void attach_on(SfP9Session *target, uint32_t fid, uint16_t tag)
{
    size_t pos = frame_begin(SF_P9_TATTACH, tag);
    w32(&pos, fid);
    w32(&pos, SF_P9_NOFID);
    wstr(&pos, "semfs");
    wstr(&pos, "");
    exchange_on(target, frame_end(pos), SF_P9_RATTACH, tag);
}

static void walk_on(SfP9Session *target, uint32_t fid, uint32_t newfid,
                    const char *name, uint16_t tag)
{
    size_t pos = frame_begin(SF_P9_TWALK, tag);
    w32(&pos, fid);
    w32(&pos, newfid);
    w16(&pos, 1);
    wstr(&pos, name);
    size_t len = exchange_on(target, frame_end(pos), SF_P9_RWALK, tag);
    assert(le16_test(response + 7) == 1 && len == 7 + 2 + 13);
}

static void open_on(SfP9Session *target, uint32_t fid, uint8_t mode,
                    uint16_t tag)
{
    size_t pos = frame_begin(SF_P9_TOPEN, tag);
    w32(&pos, fid);
    request[pos++] = mode;
    exchange_on(target, frame_end(pos), SF_P9_ROPEN, tag);
}

static void clunk_on(SfP9Session *target, uint32_t fid, uint16_t tag)
{
    size_t pos = frame_begin(SF_P9_TCLUNK, tag);
    w32(&pos, fid);
    exchange_on(target, frame_end(pos), SF_P9_RCLUNK, tag);
}

static void expect_rerror(const char *text)
{
    size_t pos = 7, len = 0;
    const uint8_t *got = rstring(&pos, &len);
    expect_name(got, len, text);
}

// A removal or rename in one connection makes fids in every other
// connection stale, even after the path is created again.
static void test_stale_fids(void)
{
    SfP9Session other;
    assert(sf_p9_init(&other, session.wal, session.index));
    attach_on(&other, 1, 400);
    assert(sf_index_write(session.index, session.wal, "/stale", 0, "old", 3,
                          NULL));
    walk_on(&session, 1, 60, "stale", 401);
    open_on(&session, 60, 2, 402);
    walk_on(&other, 1, 60, "stale", 403);
    open_on(&other, 60, 2, 404);
    size_t pos = frame_begin(SF_P9_TREMOVE, 405);
    w32(&pos, 60);
    exchange(frame_end(pos), SF_P9_RREMOVE, 405);
    assert(sf_index_write(session.index, session.wal, "/stale", 0, "NEW", 3,
                          NULL));
    pos = frame_begin(SF_P9_TWRITE, 406);
    w32(&pos, 60);
    w64(&pos, 0);
    w32(&pos, 3);
    memcpy(request + pos, "BAD", 3);
    pos += 3;
    exchange_on(&other, frame_end(pos), SF_P9_RERROR, 406);
    expect_rerror("Stale file handle");
    clunk_on(&other, 60, 407);
    assert(value_is("/stale", "NEW"));

    assert(sf_index_write(session.index, session.wal, "/m1", 0, "abc", 3,
                          NULL));
    walk_on(&other, 1, 61, "m1", 408);
    open_on(&other, 61, 2, 409);
    assert(sf_index_rename(session.index, session.wal, "/m1", "/m2", NULL,
                           NULL));
    pos = frame_begin(SF_P9_TWRITE, 410);
    w32(&pos, 61);
    w64(&pos, 0);
    w32(&pos, 1);
    request[pos++] = 'X';
    exchange_on(&other, frame_end(pos), SF_P9_RERROR, 410);
    expect_rerror("Stale file handle");
    clunk_on(&other, 61, 411);
    assert(value_is("/m2", "abc"));

    assert(sf_index_write(session.index, session.wal, "/x", 0, "src", 3,
                          NULL));
    assert(sf_index_write(session.index, session.wal, "/y", 0, "tgt", 3,
                          NULL));
    walk_on(&other, 1, 62, "y", 412);
    open_on(&other, 62, 2, 413);
    assert(sf_index_rename(session.index, session.wal, "/x", "/y", NULL,
                           NULL));
    pos = frame_begin(SF_P9_TWRITE, 414);
    w32(&pos, 62);
    w64(&pos, 0);
    w32(&pos, 1);
    request[pos++] = 'X';
    exchange_on(&other, frame_end(pos), SF_P9_RERROR, 414);
    expect_rerror("Stale file handle");
    clunk_on(&other, 62, 415);
    assert(value_is("/y", "src"));
}

// A fid that went stale stays stale when the new file at its path is renamed.
static void test_stale_fid_rename(void)
{
    assert(sf_index_write(session.index, session.wal, "/sr", 0, "old", 3,
                          NULL));
    const char *path[] = {"sr"};
    walk(1, 60, path, 1, 1, 420);
    open_fid(60, 2, true);
    walk(1, 61, path, 1, 1, 421);
    remove_fid(61, true, 422);
    assert(sf_index_write(session.index, session.wal, "/sr", 0, "new", 3,
                          NULL));
    walk(1, 61, path, 1, 1, 423);
    wstat_fid(61, "sr2", UINT64_MAX, true, 424);
    write_fid(60, 0, "BAD", 3, false, 425);
    expect_rerror("Stale file handle");
    stat_fid(61, "sr2", false, 3, 0644u, 426);
    assert(value_is("/sr2", "new"));
    clunk(60, 427);
    clunk(61, 428);
}

// A listing goes on after the last name sent, whatever was removed or added
// before it; only offset 0 and the end of the last read are valid.
static void test_changing_directory(void)
{
    char path[32];
    for (int i = 0; i < 12; i++) {
        snprintf(path, sizeof path, "/dl/f%02d", i);
        assert(sf_index_write(session.index, session.wal, path, 0, "x", 1,
                              NULL));
    }
    const char *dir[] = {"dl"};
    walk(1, 60, dir, 1, 1, 430);
    open_fid(60, 0, true);
    const uint8_t *data = NULL;
    size_t len = 0;
    uint64_t offset = 0;
    int next = 0;
    for (;;) {
        read_fid(60, offset, 200, &data, &len, 431);
        if (!len)
            break;
        for (size_t at = 0; at < len; at += 2u + le16_test(data + at)) {
            char name[16];
            snprintf(name, sizeof name, "f%02d", next++);
            assert(le16_test(data + at + 41) == 3 &&
                   !memcmp(data + at + 43, name, 3));
        }
        if (!offset) {
            assert(sf_index_remove(session.index, session.wal, "/dl/f00",
                                   NULL));
            assert(sf_index_write(session.index, session.wal, "/dl/a-longer",
                                  0, "x", 1, NULL));
        }
        offset += len;
    }
    assert(next == 12);
    read_error(60, offset - 1, 200, 432);
    read_fid(60, 0, 200, &data, &len, 433);
    assert(len && !memcmp(data + 43, "a-longer", 8));
    clunk(60, 434);
}

// No kernel client can name more than 255 bytes: such a file would be stuck.
static void remote_file(uint32_t origin, uint64_t lamport, const char *path,
                        const char *text)
{
    char scratch[] = "/tmp/semfs-p9-peer-XXXXXX";
    int fd = mkstemp(scratch);
    assert(fd >= 0 && close(fd) == 0 && unlink(scratch) == 0);
    SfWal peer;
    assert(sf_wal_open(&peer, scratch, true, true));
    uint8_t key[32] = {'p'}, value[SF_VERSION_HEAD + 8];
    size_t path_len = strlen(path), len = strlen(text);
    assert(path_len < sizeof key && len <= 8);
    memcpy(key + 1, path, path_len);
    memset(value, 0, sizeof value);
    value[7] = (uint8_t)len;
    memcpy(value + SF_VERSION_HEAD, text, len);
    SfStamp stamp = {origin, 1, lamport};
    assert(sf_wal_append_version(&peer, 3, &stamp, SF_WAL_PUT, key,
                                 path_len + 1, value, SF_VERSION_HEAD + len,
                                 NULL));
    static uint8_t record[SF_WAL_RECORD_MAX];
    size_t record_len = 0;
    assert(sf_wal_read(&peer, 1, record, sizeof record, &record_len));
    assert(sf_index_commit_remote(session.index, session.wal, record,
                                  record_len) == SF_INDEX_REMOTE_APPLIED);
    assert(sf_wal_close(&peer) && unlink(scratch) == 0);
}

// The first write to a conflict name makes it a real file. The fid that did
// it, and one opened before, stay good.
static void test_write_conflict_name(void)
{
    uint64_t lamport = session.index->lamport;
    remote_file(901, lamport + 1, "/dq/r", "one");
    remote_file(902, lamport + 2, "/dq/r", "two");
    SfIndexEntry entries[4];
    size_t count = 0;
    assert(sf_index_list(session.index, "/dq", entries, 4, &count) &&
           count == 2);
    size_t at = entries[0].name_len == 1;
    char name[256];
    assert(entries[at].name_len < sizeof name);
    memcpy(name, entries[at].name, entries[at].name_len);
    name[entries[at].name_len] = 0;
    const char *path[] = {"dq", name};
    walk(1, 60, path, 2, 2, 450);
    walk(1, 61, path, 2, 2, 451);
    open_fid(60, 1, true);
    open_fid(61, 0, true);
    write_fid(60, 0, "ONE", 3, true, 452);
    write_fid(60, 3, "+", 1, true, 453);
    const uint8_t *data = NULL;
    size_t len = 0;
    read_fid(61, 0, 16, &data, &len, 454);
    assert(len == 4 && !memcmp(data, "ONE+", 4));
    clunk(60, 455);
    clunk(61, 456);
}

static void test_long_names(void)
{
    char name[SF_P9_NAME_MAX + 2];
    memset(name, 'n', sizeof name - 1);
    name[sizeof name - 1] = 0;
    const char *none[1] = {NULL};
    walk(1, 60, none, 0, 0, 440);
    create_fid(60, name, 0644, 1, false, 441);
    expect_rerror("File name too long");
    assert(sf_index_write(session.index, session.wal, "/short", 0, "x", 1,
                          NULL));
    rename_case("short", NULL, name, UINT64_MAX, "File name too long");
    name[SF_P9_NAME_MAX] = 0;
    rename_case("short", NULL, name, UINT64_MAX, NULL);
    create_fid(60, "opened", 0644, 1, true, 442);
    create_fid(60, "again", 0644, 1, false, 443); // no longer a directory
    expect_rerror("bad fid");
    clunk(60, 444);
}

// Tremove of a file that has v2 history and a v3 write must delete it and
// survive replay of the extended delete record.
static void test_remove_v2_history(void)
{
    char tmp[] = "/tmp/semfs-p9-remove-XXXXXX";
    int fd = mkstemp(tmp);
    assert(fd >= 0 && close(fd) == 0 && unlink(tmp) == 0);
    SfWal wal;
    static SfIndex index;
    SfP9Session saved = session;
    assert(sf_wal_open(&wal, tmp, true, true));
    uint64_t seq = 0;
    assert(sf_wal_append(&wal, SF_WAL_PUT, "p/legacy", 8, "old", 3, &seq) &&
           seq == 1);
    assert(sf_index_load(&index, &wal));
    assert(sf_p9_init(&session, &wal, &index));
    send_version();
    attach_fid(1);
    const char *legacy_path[] = {"legacy"};
    walk(1, 70, legacy_path, 1, 1, 500);
    open_fid(70, 2, true);
    write_fid(70, 0, "new", 3, true, 501);
    remove_fid(70, true, 502);
    bool is_dir = false;
    assert(!sf_index_exists(&index, "/legacy", &is_dir));
    assert(sf_wal_close(&wal) && sf_wal_open(&wal, tmp, false, false) &&
           sf_index_load(&index, &wal));
    assert(!sf_index_exists(&index, "/legacy", &is_dir));
    assert(sf_wal_close(&wal) && unlink(tmp) == 0);
    session = saved;
}

int main(void)
{
    char tmp[] = "/tmp/semfs-p9-XXXXXX";
    int fd = mkstemp(tmp);
    assert(fd >= 0);
    assert(close(fd) == 0);
    assert(unlink(tmp) == 0);

    SfWal wal;
    static SfIndex index;
    assert(sf_wal_open(&wal, tmp, true, true));
    uint64_t seq = 0;
    assert(sf_wal_append(&wal, SF_WAL_PUT, "p/docs/readme", 13,
                         "hello", 5, &seq) && seq == 1);
    assert(sf_wal_append(&wal, SF_WAL_PUT, "p/docs/guide", 12,
                         "guide", 5, &seq) && seq == 2);
    assert(sf_wal_append(&wal, SF_WAL_PUT, "p/projects/a", 12,
                         "A", 1, &seq) && seq == 3);
    assert(sf_index_load(&index, &wal));
    assert(sf_p9_init(&session, &wal, &index));

    send_version();
    attach_fid(1);
    stat_fid(1, "/", true, 0, UINT32_C(0x80000000) | 0755u, 3);

    const char *readme_path[] = {"docs", "readme"};
    walk(1, 2, readme_path, 2, 2, 4);
    open_fid(2, 0, true);
    stat_fid(2, "readme", false, 5, 0644u, 5);

    const uint8_t *data = NULL;
    size_t len = 0;
    read_fid(2, 0, 100, &data, &len, 6);
    assert(len == 5 && !memcmp(data, "hello", 5));
    read_fid(2, 2, 2, &data, &len, 7);
    assert(len == 2 && !memcmp(data, "ll", 2));

    const char *docs_path[] = {"docs"};
    walk(1, 3, docs_path, 1, 1, 8);
    open_fid(3, 0, true);
    read_fid(3, 0, 4096, &data, &len, 9);
    assert(len >= 2);
    size_t first = 2 + le16_test(data);
    assert(first < len);
    assert(data[8] == 0);
    assert(le16_test(data + 41) == 5 && !memcmp(data + 43, "guide", 5));
    const uint8_t *second = data + first;
    assert(le16_test(second) == len - first - 2);
    assert(le16_test(second + 41) == 6 &&
           !memcmp(second + 43, "readme", 6));

    walk(1, 4, readme_path, 2, 2, 10);
    open_fid(4, 1, true);
    size_t pos = frame_begin(SF_P9_TWRITE, 11);
    w32(&pos, 4);
    w64(&pos, 0);
    w32(&pos, 7);
    memcpy(request + pos, "updated", 7);
    pos += 7;
    size_t wlen = exchange(frame_end(pos), SF_P9_RWRITE, 11);
    assert(wlen == 11);
    size_t body = 7;
    assert(r32(&body) == 7);
    const uint8_t *value = NULL;
    size_t value_len = 0;
    assert(sf_index_lookup(&index, "/docs/readme", &value, &value_len));
    assert(value_len == 7 && !memcmp(value, "updated", 7));
    assert(index.last_seq == 3); // Twrite stages; the commit is on clunk/sync
    stat_fid(4, "readme", false, 7, 0644u, 12);
    walk(1, 8, readme_path, 2, 2, 18);
    open_fid(8, 0, true);
    read_fid(8, 0, 10, &data, &len, 19);
    assert(len == 7 && !memcmp(data, "updated", 7));
    read_fid(8, 100, 10, &data, &len, 20);
    assert(len == 0);

    walk(1, 7, readme_path, 2, 2, 21);
    open_fid(7, 1, true);
    read_error(7, 0, 10, 22);

    pos = frame_begin(SF_P9_TWRITE, 23);
    w32(&pos, 7);
    w64(&pos, SF_FILE_MAX);
    w32(&pos, 1);
    request[pos++] = 'x';
    exchange(frame_end(pos), SF_P9_RERROR, 23);

    walk(1, 5, docs_path, 1, 1, 24);
    open_fid(5, 1, false);
    const char *missing_path[] = {"docs", "missing"};
    walk(1, 6, missing_path, 2, 1, 25);
    pos = frame_begin(SF_P9_TCLUNK, 26);
    w32(&pos, 6);
    exchange(frame_end(pos), SF_P9_RERROR, 26);
    const char *nope_path[] = {"nope"};
    walk(1, 6, nope_path, 1, 0, 27);
    // Walk in place (newfid == fid) moves the fid itself.
    walk(1, 30, NULL, 0, 0, 27);
    walk(30, 30, docs_path, 1, 1, 27);
    stat_fid(30, "docs", true, 0, UINT32_C(0x80000000) | 0755u, 27);
    pos = frame_begin(SF_P9_TCLUNK, 27);
    w32(&pos, 30);
    exchange(frame_end(pos), SF_P9_RCLUNK, 27);

    pos = frame_begin(SF_P9_TFLUSH, 28);
    w16(&pos, 4);
    size_t flen = exchange(frame_end(pos), SF_P9_RFLUSH, 28);
    assert(flen == 7);
    pos = frame_begin(SF_P9_TAUTH, 29);
    w32(&pos, 1);
    wstr(&pos, "semfs");
    wstr(&pos, "");
    exchange(frame_end(pos), SF_P9_RERROR, 29);
    pos = frame_begin(SF_P9_TWSTAT, 30);
    w32(&pos, 1);
    exchange(frame_end(pos), SF_P9_RERROR, 30);

    // OTRUNC empties; writes follow pwrite (overwrite, append, keep tail).
    const char *guide_path[] = {"docs", "guide"};
    walk(1, 9, guide_path, 2, 2, 31);
    open_fid(9, 1 | SF_P9_OTRUNC, true);
    assert(sf_index_lookup(&index, "/docs/guide", &value, &value_len) &&
           value_len == 0);
    static uint8_t big[600];
    memset(big, 'g', sizeof big);
    write_fid(9, 0, big, sizeof big, true, 32);
    write_fid(9, sizeof big, "!", 1, true, 33);
    write_fid(9, 5, "x", 1, true, 34);
    assert(sf_index_lookup(&index, "/docs/guide", &value, &value_len) &&
           value_len == 601 && value[600] == '!' && value[5] == 'x' &&
           value[6] == 'g');
    walk(1, 11, docs_path, 1, 1, 35);
    open_fid(11, 0 | SF_P9_OTRUNC, false);

    // Directory reads return whole entries only and resume at entry offsets.
    read_fid(3, 0, 4096, &data, &len, 36);
    size_t total = len;
    first = 2 + le16_test(data);
    read_fid(3, 0, (uint32_t)first, &data, &len, 37);
    assert(len == first);
    read_fid(3, first, 4096, &data, &len, 38);
    assert(len == total - first && 2u + le16_test(data) == len);
    read_fid(3, total, 4096, &data, &len, 39);
    assert(len == 0);
    read_error(3, 1, 4096, 40);
    read_error(3, 0, 10, 41);

    // Replies never exceed the negotiated msize.
    pos = frame_begin(SF_P9_TVERSION, SF_P9_NOTAG);
    w32(&pos, 256);
    wstr(&pos, "9P2000");
    exchange(frame_end(pos), SF_P9_RVERSION, SF_P9_NOTAG);
    // Tversion is a new session: old fids are gone, attach again.
    pos = frame_begin(SF_P9_TCLUNK, 42);
    w32(&pos, 3);
    exchange(frame_end(pos), SF_P9_RERROR, 42);
    attach_fid(1);
    walk(1, 10, guide_path, 2, 2, 42);
    open_fid(10, 0, true);
    read_fid(10, 0, 60000, &data, &len, 43);
    assert(len == 256 - 11 && le32_test(response) == 256);

    assert(sf_index_lookup(&index, "/projects/a", &value, &value_len));
    assert(value_len == 1 && value[0] == 'A');
    assert(sf_index_write(&index, &wal, "/projects/a", 0, "B", 1, &seq) &&
           seq == 7);
    assert(sf_index_lookup(&index, "/projects/a", &value, &value_len));
    assert(value_len == 1 && value[0] == 'B');

    assert(sf_wal_close(&wal));
    assert(sf_wal_open(&wal, tmp, false, false));
    assert(sf_index_load(&index, &wal));
    assert(sf_index_lookup(&index, "/docs/readme", &value, &value_len));
    assert(value_len == 7 && !memcmp(value, "updated", 7));
    assert(sf_index_lookup(&index, "/projects/a", &value, &value_len));
    assert(value_len == 1 && value[0] == 'B');
    assert(index.last_seq == 7);
    // Directory entries of 64 + name bytes: names of 17+18+18 fill the
    // 245 data bytes of msize 256 exactly, and all three must be returned.
    const char *fit[] = {"/dfit/aaaaaaaaaaaaaaaaa", "/dfit/bbbbbbbbbbbbbbbbbb",
                         "/dfit/cccccccccccccccccc"};
    for (int i = 0; i < 3; i++)
        assert(sf_index_write(&index, &wal, fit[i], 0, "", 0, NULL));
    const char *fit_path[] = {"dfit"};
    walk(1, 19, fit_path, 1, 1, 43);
    open_fid(19, 0, true);
    read_fid(19, 0, 4096, &data, &len, 43);
    assert(len == 256 - 11);

    // Tcreate opens the new file on the fid; Twstat renames and resizes.
    walk(1, 12, NULL, 0, 0, 44);
    create_fid(12, "new", 0644, 1, true, 45);
    write_fid(12, 0, "abc", 3, true, 46);
    wstat_fid(12, "renamed", 1, true, 47);
    assert(sf_index_lookup(&index, "/renamed", &value, &value_len) &&
           value_len == 1 && value[0] == 'a');
    assert(!sf_index_lookup(&index, "/new", &value, &value_len));
    wstat_fid(12, "", UINT64_MAX, true, 48);
    walk(1, 13, NULL, 0, 0, 49);
    create_fid(13, "renamed", 0644, 1, false, 50);
    create_fid(13, "dsub", 0x80000000u | 0755, 0, true, 51);
    wstat_fid(13, "", 0, false, 52);
    const char *dsub_path[] = {"dsub"};
    walk(1, 14, dsub_path, 1, 1, 53);
    create_fid(14, "f", 0644, 2, true, 54);
    remove_fid(13, false, 55); // non-empty; the fid is clunked anyway
    remove_fid(13, false, 56);
    remove_fid(14, true, 57);
    walk(1, 15, dsub_path, 1, 1, 58);
    remove_fid(15, true, 59);
    bool is_dir = false;
    assert(!sf_index_exists(&index, "/dsub", &is_dir));

    // Another client removes the file between this client's walk and its
    // open, stat or read (the index is shared by all sessions).
    const char *renamed_path[] = {"renamed"};
    walk(1, 16, renamed_path, 1, 1, 60);
    assert(sf_index_remove(&index, &wal, "/renamed", NULL));
    open_fid(16, 0, false);
    pos = frame_begin(SF_P9_TSTAT, 61);
    w32(&pos, 16);
    exchange(frame_end(pos), SF_P9_RERROR, 61);
    read_error(12, 0, 8, 62); // fid 12 was open on it
    // A fresh sync node refuses writes until caught up: create and OTRUNC
    // fail with Rerror, nothing is half-done.
    walk(1, 17, NULL, 0, 0, 63);
    write_fid(17, 0, "x", 1, false, 64); // not open
    index.frozen = true;
    create_fid(17, "late", 0644, 1, false, 65);
    walk(1, 18, readme_path, 2, 2, 66);
    open_fid(18, 1 | SF_P9_OTRUNC, false);
    index.frozen = false;
    assert(!sf_index_exists(&index, "/late", &is_dir));

    // Rename onto an existing name replaces it in one index rename; a name
    // starting with '/' is an absolute target. Failures change nothing.
    assert(sf_index_write(&index, &wal, "/ra", 0, "A", 1, NULL));
    assert(sf_index_write(&index, &wal, "/rb", 0, "B", 1, NULL));
    assert(sf_index_write(&index, &wal, "/rc", 0, "CCCC", 4, NULL));
    assert(sf_index_create(&index, &wal, "/da", true, NULL));
    assert(sf_index_create(&index, &wal, "/db", true, NULL));
    assert(sf_index_write(&index, &wal, "/dc/x", 0, "x", 1, NULL));
    assert(sf_index_create(&index, &wal, "/dz", true, NULL));
    rename_case("ra", NULL, "rb", UINT64_MAX, NULL); // file over file
    assert(value_is("/rb", "A") && !sf_index_exists(&index, "/ra", &is_dir));
    rename_case("da", NULL, "db", UINT64_MAX, NULL); // empty dir over empty dir
    assert(!sf_index_exists(&index, "/da", &is_dir) &&
           sf_index_exists(&index, "/db", &is_dir) && is_dir);
    rename_case("rb", NULL, "db", UINT64_MAX, "Is a directory");
    rename_case("db", NULL, "rb", UINT64_MAX, "Not a directory");
    rename_case("db", NULL, "dc", UINT64_MAX, "Directory not empty");
    rename_case("dc", NULL, "dd", UINT64_MAX, "Invalid cross-device link");
    rename_case("rb", NULL, "/dz/moved", UINT64_MAX, NULL);
    assert(value_is("/dz/moved", "A") && !sf_index_exists(&index, "/rb", &is_dir));
    rename_case("dz", "moved", "/back", UINT64_MAX, NULL);
    assert(value_is("/back", "A"));
    const char *bad[] = {"/", "/../x", "/dz/../x", "/dz/./x", "/dz//x",
                         "/dz/", "dz/x", ".."};
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
        rename_case("back", NULL, bad[i], UINT64_MAX, "rename failed");
    rename_case("db", NULL, "/db/sub", UINT64_MAX, "Invalid argument");
    rename_case("back", NULL, "/none/x", UINT64_MAX, "file does not exist");
    rename_case("rc", NULL, "/back/x", UINT64_MAX, "Not a directory");
    // All or nothing: a refused rename must not have truncated first.
    rename_case("rc", NULL, "db", 1, "Is a directory");
    rename_case("rc", NULL, "/none/x", 1, "file does not exist");
    assert(value_is("/rc", "CCCC") && value_is("/back", "A"));
    rename_case("rc", NULL, "/dz/c", 2, NULL); // both in one wstat
    assert(value_is("/dz/c", "CC"));
    // A 180 KB file goes through the chunk tree: staged reads, clunk commit,
    // committed reads across chunk boundaries.
    send_version();
    attach_fid(1);
    walk(1, 20, NULL, 0, 0, 200);
    create_fid(20, "large", 0644, 1, true, 201);
    static uint8_t large_data[180000], large_got[180000];
    for (size_t i = 0; i < sizeof large_data; i++)
        large_data[i] = (uint8_t)(i * 17 + 3);
    for (size_t at = 0; at < sizeof large_data; at += 8000) {
        size_t n = sizeof large_data - at < 8000 ? sizeof large_data - at
                                                 : 8000;
        write_fid(20, at, large_data + at, (uint32_t)n, true,
                  (uint16_t)(202 + at / 8000));
    }
    const char *large_path[] = {"large"};
    walk(1, 21, large_path, 1, 1, 205);
    open_fid(21, 0, true);
    for (size_t at = 0; at < sizeof large_data; at += 8000) {
        size_t want = sizeof large_data - at < 8000 ? sizeof large_data - at
                                                    : 8000;
        read_fid(21, at, (uint32_t)want, &data, &len,
                 (uint16_t)(206 + at / 8000));
        assert(len == want && !memcmp(data, large_data + at, want));
    }
    clunk(20, 230); // commits the session
    memset(large_got, 0, sizeof large_got);
    for (size_t at = 0; at < sizeof large_got; at += 8000) {
        size_t want = sizeof large_got - at < 8000 ? sizeof large_got - at
                                                   : 8000;
        read_fid(21, at, (uint32_t)want, &data, &len,
                 (uint16_t)(231 + at / 8000));
        assert(len == want);
        memcpy(large_got + at, data, len);
    }
    assert(!memcmp(large_got, large_data, sizeof large_data));
    read_fid(21, 59990, 20, &data, &len, 260);
    assert(len == 20 && !memcmp(data, large_data + 59990, 20));
    clunk(21, 261);
    // A sparse file up to SF_FILE_MAX works; one byte past it is refused.
    walk(1, 22, NULL, 0, 0, 262);
    create_fid(22, "maxfile", 0644, 1, true, 263);
    write_fid(22, SF_FILE_MAX - 1, "z", 1, true, 264);
    stat_fid(22, "maxfile", false, SF_FILE_MAX, 0644u, 265);
    write_fid(22, SF_FILE_MAX, "x", 1, false, 266);
    write_fid(22, SF_FILE_MAX - 1, "xy", 2, false, 267);
    wstat_fid(22, "", SF_FILE_MAX + 1, false, 268);
    clunk(22, 270);
    const char *max_path[] = {"maxfile"};
    walk(1, 23, max_path, 1, 1, 271);
    open_fid(23, 0, true);
    read_fid(23, SF_FILE_MAX - 1, 2, &data, &len, 272);
    assert(len == 1 && data[0] == 'z');
    clunk(23, 273);
    test_request_edges();
    test_sequences();
    test_stale_fids();
    test_stale_fid_rename();
    test_changing_directory();
    test_long_names();
    test_write_conflict_name();
    test_remove_v2_history();
    assert(sf_wal_close(&wal));
    assert(unlink(tmp) == 0);
    puts("p9 tests passed");
    return 0;
}
