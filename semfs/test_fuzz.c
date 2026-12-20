#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700 // glibc < 2.12 shows pread/mkstemp only with XSI
#include "auth.h"
#include "frame.h"
#include "p9.h"
#include "sync.h"
#include "transport.h"

#undef NDEBUG // checks have side effects: never compile them out
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include "os.h"
#else
#include <unistd.h>
#endif

// Fuzzes every parser that takes bytes from a peer or a 9P client, with the
// standard library only (no libFuzzer on Apple clang or old gcc). Inputs are
// valid messages mutated byte-wise, plus well-formed messages with hostile
// field values so the checks behind the parsers run too. Build with
// -fsanitize=address,undefined to catch memory errors; the asserts check
// that outputs stay in bounds, forged packets never open, and every WAL the
// fuzzer made replays to the same state.
// Usage: test_fuzz [iterations] [seed]

static uint64_t rng = 0x9e3779b97f4a7c15u;

static uint64_t rnd(void) // xorshift64*
{
    rng ^= rng >> 12;
    rng ^= rng << 25;
    rng ^= rng >> 27;
    return rng * 0x2545f4914f6cdd1dU;
}

static size_t below(size_t n)
{
    return n ? (size_t)(rnd() % n) : 0;
}

static void fill(uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++)
        p[i] = (uint8_t)rnd();
}

// One to four edits: bit flip, extreme byte, random byte, cut, random tail,
// extreme 32-bit field (length and count fields are 2..8 bytes wide).
static size_t mutate(uint8_t *buf, size_t len, size_t cap)
{
    static const uint8_t edge[] = {0, 1, 0x7f, 0x80, 0xfe, 0xff};
    for (unsigned ops = 1 + (unsigned)below(4); ops; ops--) {
        switch (below(6)) {
        case 0:
            if (len)
                buf[below(len)] ^= (uint8_t)(1u << below(8));
            break;
        case 1:
            if (len)
                buf[below(len)] = edge[below(sizeof edge)];
            break;
        case 2:
            if (len)
                buf[below(len)] = (uint8_t)rnd();
            break;
        case 3:
            len = below(len + 1);
            break;
        case 4: {
            size_t add = below(64);
            if (add > cap - len)
                add = cap - len;
            fill(buf + len, add);
            len += add;
            break;
        }
        default:
            if (len >= 4) {
                uint32_t v = below(2) ? 0xffffffffu : (uint32_t)below(70000);
                size_t at = below(len - 3);
                for (unsigned i = 0; i < 4; i++)
                    buf[at + i] = (uint8_t)(v >> (below(2) ? 8 * i : 24 - 8 * i));
            }
            break;
        }
    }
    return len;
}

static void fresh_file(char *path)
{
    strcpy(path, "/tmp/semfs-fuzz-XXXXXX");
    int fd = mkstemp(path);
    assert(fd >= 0 && close(fd) == 0 && unlink(path) == 0);
}

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
           (uint32_t)p[3] << 24;
}

// wirebus: frame header, data and parity receive, acks and SACKs.
static void fuzz_wire(unsigned iters)
{
    static WbTx tx;
    static WbRx rx;
    static WbPacket pool[16];
    static uint8_t buf[WB_MTU + 64], body[WB_BODY];
    WbConfig cfg = {7, 2500, 20000, 4, false, true};
    assert(wb_init(&tx, &rx, cfg));
    unsigned pooled = 0;
    uint64_t now = 1;
    for (unsigned i = 0; i < iters; i++) {
        now += below(5000);
        WbPacket data, parity, sack;
        size_t n = 1 + below(WB_BODY);
        fill(body, n);
        if (wb_send(&tx, now, body, n, &data, &parity)) {
            pool[pooled++ % 16] = data;
            if (parity.len)
                pool[pooled++ % 16] = parity;
        }
        if (wb_sack(&rx, now, &sack))
            pool[pooled++ % 16] = sack;
        if (wb_retry(&tx, now, &data))
            pool[pooled++ % 16] = data;
        if (!pooled)
            continue;
        const WbPacket *seed = &pool[below(pooled < 16 ? pooled : 16)];
        size_t len = seed->len;
        memcpy(buf, seed->bytes, len);
        if (below(2)) // half stay valid, so the receiver's state moves on
            len = mutate(buf, len, sizeof buf);
        Frame frame;
        if (wb_decode(buf, len, &frame))
            assert(frame.payload == buf + WB_HEADER &&
                   frame.size == len - WB_HEADER);
        wb_receive(&rx, now, buf, len);
        wb_ack(&tx, now, buf, len);
        WbData out;
        for (unsigned k = 0; k < 2 * WB_WINDOW; k++) {
            if (wb_play(&rx, now, &out) != WB_PLAY)
                break;
            assert(out.len <= WB_BODY);
        }
    }
}

// Every forged, cut or replayed packet must fail, and must not stop the
// authentic one from opening.
static void fuzz_auth(unsigned iters)
{
    uint8_t psk[32];
    fill(psk, sizeof psk);
    SfAuth a, b;
    assert(sf_auth_init(&a, psk, sizeof psk, 1, 2, 1, 0));
    assert(sf_auth_init(&b, psk, sizeof psk, 2, 1, 1, 0));
    static uint8_t msg[1100], wire[1200], forged[1300], out[1300];
    for (unsigned i = 0; i < iters; i++) {
        size_t n = below(sizeof msg), wlen = 0, olen = 0;
        bool advanced;
        fill(msg, n);
        assert(sf_auth_seal(&a, msg, n, wire, sizeof wire, &wlen));
        memcpy(forged, wire, wlen);
        size_t flen = mutate(forged, wlen, sizeof forged);
        bool same = flen == wlen && !memcmp(forged, wire, wlen);
        bool forged_ok = sf_auth_open(&b, forged, flen, out, sizeof out,
                                      &olen, &advanced);
        bool real_ok = sf_auth_open(&b, wire, wlen, out, sizeof out, &olen,
                                    &advanced);
        if (same)
            assert(forged_ok && !real_ok); // the second open is a replay
        else
            assert(!forged_ok && real_ok && olen == n && !memcmp(out, msg, n));
        assert(!sf_auth_open(&b, wire, wlen, out, sizeof out, &olen, &advanced));
        flen = below(sizeof forged);
        fill(forged, flen);
        assert(!sf_auth_open(&b, forged, flen, out, sizeof out, &olen,
                             &advanced));
    }
}

static uint8_t record[SF_WAL_RECORD_MAX + 64];

// A record with a valid CRC whose stamp, op, key and value are arbitrary.
// Most are plausible (small dots that collide: same dot, other content), so
// the merge runs deep; one in four is plainly hostile and gets refused.
static bool hostile_append(SfWal *wal, const SfIndex *peer)
{
    static const uint32_t origins[] = {0, 1, 2, 3, 9, 0xffffffffu};
    static const char alphabet[] = "pte/ab";
    bool odd = below(4) == 0;
    uint32_t origin = odd ? origins[below(6)] : 1 + (uint32_t)below(3);
    // Mostly the receiver's next dot of that origin, sometimes an old one again.
    uint64_t next = peer ? sf_index_vv(peer, origin) + 1 : 1;
    uint64_t oseq = odd ? below(8) : below(4) ? next : 1 + below(next);
    SfStamp stamp = {origin, oseq, odd && below(2) ? rnd() : oseq + below(4)};
    unsigned op = odd ? 1 + (unsigned)below(7) // 7 is no op at all
                      : 1 + (unsigned)below(2);
    static const char *paths[] = {"/a", "/b", "/d", "/d/x", "/d/y"};
    uint8_t key[32], value[2500];
    size_t key_len = 0, value_len = below(8) ? below(64) : below(sizeof value);
    if (odd) {
        key_len = below(sizeof key);
        for (size_t i = 0; i < key_len; i++)
            key[i] = below(16) ? (uint8_t)alphabet[below(sizeof alphabet)]
                               : (uint8_t)rnd(); // sizeof keeps the NUL
        if (key_len)
            key[0] = (uint8_t)"pte"[below(3)];
    } else { // file, directory, tag or edge on a few shared paths
        uint8_t kind = (uint8_t)"pdte"[below(4)];
        const char *path = paths[below(5)];
        key[key_len++] = kind;
        memcpy(key + key_len, path, strlen(path));
        key_len += strlen(path);
        if (kind == 't' || kind == 'e') {
            const char *second = kind == 't' ? "red" : paths[below(5)];
            key[key_len++] = 0;
            memcpy(key + key_len, second, strlen(second));
            key_len += strlen(second);
        }
        if (kind != 'p' || op == SF_WAL_DELETE)
            value_len = 0;
    }
    fill(value, value_len);
    if (op == SF_WAL_RETIRE && below(2)) {
        value_len = 12;
        memset(value, 0, 3);
        value[3] = (uint8_t)below(4);
    }
    return sf_wal_append_stamped(wal, &stamp, op, key_len ? key : NULL,
                                 key_len, value_len ? value : NULL, value_len,
                                 NULL);
}

static void wal_seed(SfWal *wal)
{
    uint64_t seq;
    assert(sf_wal_append(wal, SF_WAL_PUT, "p/a", 3, "hello", 5, &seq));
    assert(sf_wal_append(wal, SF_WAL_DELETE, "p/a", 3, NULL, 0, &seq));
    SfStamp ident = {5, 0, 0};
    assert(sf_wal_append_stamped(wal, &ident, SF_WAL_IDENT, NULL, 0, NULL, 0,
                                 &seq));
    while (wal->next_seq < 40)
        hostile_append(wal, NULL);
}

// Record parser, and whole WAL files: open, replay and read back.
static void fuzz_wal(unsigned iters)
{
    char path[64], copy[64];
    fresh_file(path);
    SfWal wal, other;
    static SfIndex index;
    static uint8_t file[256 * 1024];
    assert(sf_wal_open(&wal, path, true, true));
    wal_seed(&wal);
    int fd = open(path, O_RDONLY);
    assert(fd >= 0);
    ssize_t got = read(fd, file, sizeof file);
    assert(got > 0 && (size_t)got < sizeof file && close(fd) == 0);
    size_t file_len = (size_t)got;
    for (unsigned i = 0; i < iters; i++) {
        size_t len = 0;
        assert(sf_wal_read(&wal, 1 + below(wal.next_seq - 1), record,
                           sizeof record, &len));
        len = mutate(record, len, sizeof record);
        unsigned op;
        uint64_t seq;
        const uint8_t *key, *value;
        size_t key_len, value_len;
        if (sf_wal_parse_record(record, len, &op, &seq, &key, &key_len, &value,
                                &value_len)) {
            assert(!key_len || (key >= record && key + key_len <= record + len));
            // The value is last and ends the record: no trailing bytes.
            assert(value >= record && value + value_len == record + len);
            SfStamp stamp;
            sf_wal_record_stamp(record, &stamp);
        }
        if (i % 32)
            continue;
        static uint8_t bad[sizeof file + 64];
        memcpy(bad, file, file_len);
        size_t bad_len = file_len;
        for (unsigned k = 1 + (unsigned)below(3); k; k--)
            bad_len = mutate(bad, bad_len, sizeof bad);
        fresh_file(copy);
        fd = open(copy, O_WRONLY | O_CREAT | O_EXCL, 0600);
        assert(fd >= 0 && write(fd, bad, bad_len) == (ssize_t)bad_len &&
               close(fd) == 0);
        if (sf_wal_open(&other, copy, false, below(2))) {
            sf_index_load(&index, &other);
            for (uint64_t s = 1; s < other.next_seq; s++)
                assert(sf_wal_read(&other, s, record, sizeof record, &len));
            assert(sf_wal_close(&other));
        }
        assert(unlink(copy) == 0);
    }
    assert(sf_wal_close(&wal) && unlink(path) == 0);
}

// Sync receiver: fragments and packed payloads, mutated or reordered, plus
// valid records with hostile stamps through the real merge.
static void fuzz_sync(unsigned iters)
{
    char dest_path[64], src_path[64];
    static SfWal dest, src;
    static SfIndex dest_index, check;
    static SfSyncRx rx;
    static uint8_t payload[2 * (SF_SYNC_HEADER + SF_SYNC_CHUNK) + 64];
    fresh_file(dest_path);
    assert(sf_wal_open(&dest, dest_path, true, true));
    SfStamp ident = {9, 0, 0};
    assert(sf_wal_append_stamped(&dest, &ident, SF_WAL_IDENT, NULL, 0, NULL, 0,
                                 NULL));
    assert(sf_index_load(&dest_index, &dest) && dest_index.self == 9);
    dest_index.gc_candidate = 0; // replicated: no GC until horizons say so
    bool link = false;
    for (unsigned i = 0; i < iters; i++) {
        if (!link) { // new peer log, replayed from its first record
            fresh_file(src_path);
            assert(sf_wal_open(&src, src_path, true, true));
            sf_sync_rx_init(&rx);
            link = true;
        }
        while (src.next_seq <= rx.agreed + 1)
            hostile_append(&src, &dest_index);
        uint64_t seq = rx.agreed + 1;
        size_t len = 0, plen = 0;
        assert(sf_wal_read(&src, seq, record, sizeof record, &len));
        uint16_t frags = (uint16_t)((len + SF_SYNC_CHUNK - 1) / SF_SYNC_CHUNK);
        enum SfSyncResult r = SF_SYNC_OK;
        switch (below(4)) {
        case 0: // one fragment, mutated
            assert(sf_sync_pack_fragment(seq, record, len,
                                         (uint16_t)below(frags), payload,
                                         sizeof payload, &plen));
            plen = mutate(payload, plen, sizeof payload);
            r = sf_sync_rx_apply(&rx, &dest, &dest_index, payload, plen, NULL);
            break;
        case 1: { // fragments in random order, with repeats, maybe two packed
            for (unsigned k = 0; k < 2u * frags; k++) {
                assert(sf_sync_pack_fragment(seq, record, len,
                                             (uint16_t)below(frags), payload,
                                             sizeof payload, &plen));
                if (below(4) == 0 && plen <= SF_SYNC_HEADER + SF_SYNC_CHUNK) {
                    size_t more = 0;
                    assert(sf_sync_pack_fragment(seq, record, len, 0,
                                                 payload + plen,
                                                 sizeof payload - plen, &more));
                    plen += more;
                }
                r = sf_sync_rx_apply(&rx, &dest, &dest_index, payload, plen,
                                     NULL);
                assert(r <= SF_SYNC_FRAG_GAP);
            }
            break;
        }
        default: // in order, as a healthy link sends it
            for (uint16_t f = 0; f < frags; f++) {
                assert(sf_sync_pack_fragment(seq, record, len, f, payload,
                                             sizeof payload, &plen));
                r = sf_sync_rx_apply(&rx, &dest, &dest_index, payload, plen,
                                     NULL);
            }
            // DUPLICATE: an earlier link already brought this dot.
            assert(r == SF_SYNC_OK || r == SF_SYNC_DUPLICATE ||
                   r == SF_SYNC_INVALID || r == SF_SYNC_FRAG_GAP);
            if (r == SF_SYNC_INVALID || r == SF_SYNC_FRAG_GAP ||
                src.next_seq > 200) {
                assert(sf_wal_close(&src) && unlink(src_path) == 0);
                link = false;
            }
            break;
        }
        assert(r <= SF_SYNC_FRAG_GAP);
    }
    if (link)
        assert(sf_wal_close(&src) && unlink(src_path) == 0);
    // What merged live must be what a restart replays.
    assert(sf_index_load(&check, &dest));
    static const uint32_t origins[] = {0, 1, 2, 3, 5, 9, 0xffffffffu};
    for (unsigned k = 0; k < 7; k++)
        assert(sf_index_vv(&check, origins[k]) ==
               sf_index_vv(&dest_index, origins[k]));
    assert(sf_wal_close(&dest) && unlink(dest_path) == 0);
}

static uint8_t request[SF_P9_MAX_MSG + 64], response[SF_P9_MAX_MSG];

static void w16(size_t *pos, uint16_t v)
{
    request[(*pos)++] = (uint8_t)v;
    request[(*pos)++] = (uint8_t)(v >> 8);
}

static void w32(size_t *pos, uint32_t v)
{
    w16(pos, (uint16_t)v);
    w16(pos, (uint16_t)(v >> 16));
}

static void w64(size_t *pos, uint64_t v)
{
    w32(pos, (uint32_t)v);
    w32(pos, (uint32_t)(v >> 32));
}

static void wstr(size_t *pos, const char *text)
{
    size_t len = strlen(text);
    w16(pos, (uint16_t)len);
    memcpy(request + *pos, text, len);
    *pos += len;
}

static uint32_t any_fid(void)
{
    return below(8) ? (uint32_t)below(4) : below(2) ? SF_P9_NOFID
                                                     : (uint32_t)rnd();
}

static const char *any_name(void)
{
    // Names that exist (or get created) come first and most often.
    static const char *names[] = {"docs", "readme", "new", "dir", "a", "..",
                                  ".", "", "x/y"};
    return names[below(2) ? below(4) : below(9)];
}

static uint64_t any_u64(void)
{
    static const uint64_t v[] = {0, 1, 100, 8192, 65535, UINT64_MAX};
    return below(2) ? v[below(6)] : below(70000);
}

// One well-formed request of a random type with random fields.
static size_t p9_request(void)
{
    // Weighted: clunk and remove (which clunks even when it fails) drop fids,
    // so they are rarer than the requests that build state up.
    static const uint8_t types[] = {
        SF_P9_TVERSION, SF_P9_TAUTH,  SF_P9_TATTACH, SF_P9_TATTACH, SF_P9_TFLUSH,
        SF_P9_TWALK,    SF_P9_TWALK,  SF_P9_TWALK,   SF_P9_TOPEN,   SF_P9_TOPEN,
        SF_P9_TOPEN,    SF_P9_TCREATE, SF_P9_TCREATE, SF_P9_TREAD,  SF_P9_TREAD,
        SF_P9_TREAD,    SF_P9_TWRITE, SF_P9_TWRITE,  SF_P9_TWRITE,  SF_P9_TCLUNK,
        SF_P9_TREMOVE,  SF_P9_TSTAT,  SF_P9_TWSTAT};
    // Tversion is rare: it drops every fid, so the rest would only see Rerror.
    uint8_t type = below(16) ? types[1 + below(sizeof types - 1)]
                   : below(16) ? (uint8_t)rnd() : SF_P9_TVERSION;
    size_t pos = 4;
    request[pos++] = type;
    w16(&pos, (uint16_t)(below(4) ? below(8) : rnd()));
    switch (type) {
    case SF_P9_TVERSION:
        w32(&pos, (uint32_t)any_u64());
        wstr(&pos, below(4) ? "9P2000" : any_name());
        break;
    case SF_P9_TAUTH:
    case SF_P9_TATTACH:
        w32(&pos, any_fid());
        w32(&pos, below(8) ? SF_P9_NOFID : any_fid());
        wstr(&pos, "semfs");
        wstr(&pos, below(4) ? "" : any_name());
        break;
    case SF_P9_TFLUSH:
        w16(&pos, (uint16_t)rnd());
        break;
    case SF_P9_TWALK: {
        uint32_t fid = any_fid();
        w32(&pos, fid);
        w32(&pos, below(2) ? fid : any_fid()); // in place, or a clone
        unsigned n = (unsigned)(below(4) ? below(3) : below(18)); // limit 16
        w16(&pos, (uint16_t)n);
        while (n--)
            wstr(&pos, any_name());
        break;
    }
    case SF_P9_TOPEN:
        w32(&pos, any_fid());
        request[pos++] = below(4) ? (uint8_t)(below(3) | (below(4) ? 0 : 0x10))
                                  : (uint8_t)rnd();
        break;
    case SF_P9_TCREATE:
        w32(&pos, any_fid());
        wstr(&pos, any_name());
        w32(&pos, below(2) ? 0644u : below(2) ? 0x800001edu : (uint32_t)rnd());
        request[pos++] = (uint8_t)below(4);
        break;
    case SF_P9_TREAD:
        w32(&pos, any_fid());
        w64(&pos, any_u64());
        w32(&pos, (uint32_t)any_u64());
        break;
    case SF_P9_TWRITE: {
        w32(&pos, any_fid());
        w64(&pos, any_u64());
        size_t n = below(200);
        w32(&pos, below(8) ? (uint32_t)n : (uint32_t)any_u64());
        fill(request + pos, n);
        pos += n;
        break;
    }
    case SF_P9_TWSTAT: {
        w32(&pos, any_fid());
        size_t n = pos;
        w16(&pos, 0);
        size_t start = pos;
        w16(&pos, 0);
        memset(request + pos, 0xff, 31); // type dev qid mode atime mtime
        if (below(4) == 0)
            fill(request + pos, 31);
        pos += 31;
        w64(&pos, below(2) ? UINT64_MAX : any_u64());
        wstr(&pos, below(2) ? "" : any_name());
        wstr(&pos, "");
        wstr(&pos, "");
        wstr(&pos, "");
        request[n] = (uint8_t)(pos - start);
        request[n + 1] = (uint8_t)((pos - start) >> 8);
        request[start] = (uint8_t)(pos - start - 2);
        request[start + 1] = (uint8_t)((pos - start - 2) >> 8);
        break;
    }
    default: // clunk, remove, stat, unknown types
        w32(&pos, any_fid());
        break;
    }
    request[0] = (uint8_t)pos;
    request[1] = (uint8_t)(pos >> 8);
    request[2] = (uint8_t)(pos >> 16);
    request[3] = 0;
    return pos;
}

static void fuzz_p9(unsigned iters)
{
    char path[64];
    fresh_file(path);
    static SfWal wal;
    static SfIndex index, check;
    static SfP9Session session;
    assert(sf_wal_open(&wal, path, true, true));
    uint64_t seq;
    assert(sf_wal_append(&wal, SF_WAL_PUT, "p/docs/readme", 13, "hello", 5,
                         &seq));
    assert(sf_index_load(&index, &wal) && sf_p9_init(&session, &wal, &index));
    size_t pos = 4, out = 0;
    request[pos++] = SF_P9_TVERSION;
    w16(&pos, SF_P9_NOTAG);
    w32(&pos, 8192);
    wstr(&pos, "9P2000");
    memset(request, 0, 4);
    request[0] = (uint8_t)pos;
    assert(sf_p9_handle(&session, request, pos, response, sizeof response,
                        &out) && response[4] == SF_P9_RVERSION);
    for (unsigned i = 0; i < iters; i++) {
        size_t len = p9_request();
        out = 0;
        if (below(4) == 0)
            len = mutate(request, len, sizeof request);
        if (sf_p9_handle(&session, request, len, response, sizeof response,
                         &out))
            assert(out >= 7 && out <= sizeof response && le32(response) == out);
    }
    assert(sf_index_load(&check, &wal) &&
           sf_index_vv(&check, index.self) == sf_index_vv(&index, index.self));
    assert(sf_wal_close(&wal) && unlink(path) == 0);
}

int main(int argc, char **argv)
{
    unsigned iters = argc > 1 ? (unsigned)strtoul(argv[1], NULL, 10) : 20000;
    uint64_t seed = argc > 2 ? strtoull(argv[2], NULL, 0) : 0;
    rng ^= seed << 1; // rng stays odd: xorshift state must never be 0
    fuzz_wire(iters);
    fuzz_auth(iters);
    fuzz_wal(iters);
    fuzz_sync(iters);
    fuzz_p9(iters / 8); // writes fsync each time
    printf("fuzz tests passed: %u iterations, seed %#llx\n", iters,
           (unsigned long long)seed);
    return 0;
}
