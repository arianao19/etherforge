#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700 // glibc < 2.12 shows pread/mkstemp only with XSI
#include "wal.h"

#undef NDEBUG // checks have side effects: never compile them out
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include "os.h"
#else
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

typedef struct {
    unsigned count;
    unsigned op[16];
    uint64_t seq[16];
    char key[16][64];
    unsigned key_len[16];
    uint8_t value[16][64];
    unsigned value_len[16];
    SfStamp stamp[16];
} Trace;

static bool apply(void *ctx, unsigned op, uint64_t seq, unsigned version,
                  const SfStamp *stamp, const uint8_t *key, size_t key_len,
                  const uint8_t *value, size_t value_len, uint64_t offset,
                  uint32_t record_len)
{
    (void)version, (void)offset, (void)record_len;
    Trace *trace = ctx;
    assert(trace->count < 16 && key_len <= sizeof trace->key[0] &&
           value_len <= sizeof trace->value[0]);
    unsigned i = trace->count++;
    trace->op[i] = op;
    trace->seq[i] = seq;
    trace->key_len[i] = (unsigned)key_len;
    trace->value_len[i] = (unsigned)value_len;
    trace->stamp[i] = *stamp;
    if (key_len)
        memcpy(trace->key[i], key, key_len);
    if (value_len)
        memcpy(trace->value[i], value, value_len);
    return true;
}

static void append_text(SfWal *wal, unsigned op, const char *key,
                        const char *value, uint64_t expected)
{
    uint64_t seq = 0;
    size_t key_len = strlen(key), value_len = value ? strlen(value) : 0;
    assert(sf_wal_append(wal, op, key, key_len, value, value_len, &seq));
    assert(seq == expected);
}

static void expect_record(const Trace *trace, unsigned i, unsigned op,
                          uint64_t seq, const char *key, const char *value)
{
    assert(trace->count > i && trace->op[i] == op && trace->seq[i] == seq);
    assert(trace->key_len[i] == strlen(key) && trace->value_len[i] == strlen(value));
    assert(!memcmp(trace->key[i], key, trace->key_len[i]));
    if (trace->value_len[i])
        assert(!memcmp(trace->value[i], value, trace->value_len[i]));
}

static bool same_stamp(const SfStamp *a, uint32_t origin, uint64_t oseq,
                       uint64_t lamport)
{
    return a->origin == origin && a->oseq == oseq && a->lamport == lamport;
}

// v2 records carry a stamp under the CRC; v1 and v2 mix in one WAL.
static void test_v2(void)
{
    char path[] = "/tmp/semfs-wal2-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0 && close(fd) == 0 && unlink(path) == 0);
    SfWal wal;
    assert(sf_wal_open(&wal, path, true, true));
    append_text(&wal, SF_WAL_PUT, "pa", "1", 1); // v1
    SfStamp ident = {0xabcdef01u, 0, 0}, put = {0xabcdef01u, 1, 7};
    SfStamp noop = {42, 3, 9}, horizon = {0, 0, 5};
    uint64_t seq = 0;
    assert(sf_wal_append_stamped(&wal, &ident, SF_WAL_IDENT, NULL, 0, NULL, 0,
                                 &seq) && seq == 2);
    assert(sf_wal_append_stamped(&wal, &put, SF_WAL_PUT, "pb", 2, "22", 2,
                                 &seq) && seq == 3);
    assert(sf_wal_append_stamped(&wal, &noop, SF_WAL_NOOP, NULL, 0, NULL, 0,
                                 &seq) && seq == 4);
    assert(sf_wal_append_stamped(&wal, &horizon, SF_WAL_HORIZON, NULL, 0,
                                 NULL, 0, &seq) && seq == 5);
    // Meta ops carry no key; data ops need one; v1 cannot hold meta ops.
    assert(!sf_wal_append_stamped(&wal, &noop, SF_WAL_NOOP, "k", 1, NULL, 0,
                                  NULL));
    assert(!sf_wal_append_stamped(&wal, &put, SF_WAL_PUT, NULL, 0, NULL, 0,
                                  NULL));
    assert(!sf_wal_append(&wal, SF_WAL_NOOP, "k", 1, NULL, 0, NULL));
    assert(!sf_wal_append_stamped(&wal, &put, 7, "k", 1, NULL, 0, NULL));
    // RETIRE: v2 only, no key, exactly origin u32 + oseq u64 of value.
    const uint8_t cut[12] = {0, 0, 0, 42, 0, 0, 0, 0, 0, 0, 0, 3};
    assert(!sf_wal_append_stamped(&wal, &put, SF_WAL_RETIRE, NULL, 0, cut, 11,
                                  NULL));
    assert(!sf_wal_append_stamped(&wal, &put, SF_WAL_RETIRE, "k", 1, cut, 12,
                                  NULL));
    assert(!sf_wal_append(&wal, SF_WAL_RETIRE, NULL, 0, cut, 12, NULL));
    assert(sf_wal_close(&wal));

    Trace trace;
    memset(&trace, 0, sizeof trace);
    assert(sf_wal_open(&wal, path, false, false) && wal.next_seq == 6);
    assert(sf_wal_scan(&wal, apply, &trace) && trace.count == 5);
    assert(same_stamp(&trace.stamp[0], 0, 1, 1)); // v1 reads as origin 0
    assert(trace.op[1] == SF_WAL_IDENT &&
           same_stamp(&trace.stamp[1], 0xabcdef01u, 0, 0));
    expect_record(&trace, 2, SF_WAL_PUT, 3, "pb", "22");
    assert(same_stamp(&trace.stamp[2], 0xabcdef01u, 1, 7));
    assert(trace.op[3] == SF_WAL_NOOP && trace.key_len[3] == 0 &&
           same_stamp(&trace.stamp[3], 42, 3, 9));
    assert(trace.op[4] == SF_WAL_HORIZON && trace.stamp[4].lamport == 5);

    static uint8_t record[SF_WAL_RECORD_MAX];
    size_t len = 0;
    unsigned op = 0;
    SfStamp got;
    assert(sf_wal_read(&wal, 3, record, sizeof record, &len) &&
           len == SF_WAL_HEADER_V2 + 4);
    assert(sf_wal_parse_record(record, len, &op, &seq, NULL, NULL, NULL,
                               NULL) &&
           op == SF_WAL_PUT && seq == 3);
    sf_wal_record_stamp(record, &got);
    assert(same_stamp(&got, 0xabcdef01u, 1, 7));
    record[40] ^= 1; // stamp bytes are under the CRC
    assert(!sf_wal_parse_record(record, len, NULL, NULL, NULL, NULL, NULL,
                                NULL));
    assert(sf_wal_close(&wal));

    // A flipped stamp byte on disk is corruption, not a torn tail.
    int raw = open(path, O_RDWR);
    uint8_t byte = 0;
    off_t at = 28 + 2 + 1 + SF_WAL_HEADER_V2 + 30; // record 3, stamp field
    assert(raw >= 0 && pread(raw, &byte, 1, at) == 1);
    byte ^= 0x80;
    assert(pwrite(raw, &byte, 1, at) == 1 && close(raw) == 0);
    assert(!sf_wal_open(&wal, path, false, true));
    assert(unlink(path) == 0);
}

static void expect_value(SfWal *wal, uint64_t seq, const char *text)
{
    static uint8_t record[SF_WAL_RECORD_MAX];
    size_t len = 0, value_len = 0;
    const uint8_t *value = NULL;
    assert(sf_wal_read(wal, seq, record, sizeof record, &len));
    assert(sf_wal_parse_record(record, len, NULL, NULL, NULL, NULL, &value,
                               &value_len));
    assert(value_len == strlen(text) && !memcmp(value, text, value_len));
}

// sf_wal_read caches log bytes: after a truncate rewrites a seq, or another
// log is opened in the same SfWal, it must never serve the old bytes.
static void test_read_window(void)
{
    char a[] = "/tmp/semfs-walr-XXXXXX", b[] = "/tmp/semfs-walr-XXXXXX";
    int fd = mkstemp(a);
    assert(fd >= 0 && close(fd) == 0 && unlink(a) == 0);
    fd = mkstemp(b);
    assert(fd >= 0 && close(fd) == 0 && unlink(b) == 0);
    SfWal wal;
    assert(sf_wal_open(&wal, a, true, true));
    const char *old[] = {"old1", "old2", "old3"};
    for (unsigned i = 0; i < 3; i++)
        assert(sf_wal_append(&wal, SF_WAL_PUT, "k", 1, old[i], 4, NULL));
    expect_value(&wal, 3, "old3");
    assert(sf_wal_truncate(&wal, 2));
    assert(sf_wal_append(&wal, SF_WAL_PUT, "k", 1, "new", 3, NULL));
    expect_value(&wal, 2, "new");
    expect_value(&wal, 1, "old1");
    assert(sf_wal_close(&wal));
    assert(sf_wal_open(&wal, b, true, true));
    assert(sf_wal_append(&wal, SF_WAL_PUT, "k", 1, "bbb", 3, NULL));
    expect_value(&wal, 1, "bbb");
    assert(sf_wal_close(&wal) && unlink(a) == 0 && unlink(b) == 0);
}

static bool count_records(void *ctx, unsigned op, uint64_t seq,
                          unsigned version, const SfStamp *stamp,
                          const uint8_t *key, size_t key_len,
                          const uint8_t *value, size_t value_len,
                          uint64_t offset, uint32_t record_len)
{
    (void)op, (void)version, (void)stamp, (void)key, (void)key_len,
        (void)value, (void)value_len, (void)offset, (void)record_len;
    unsigned *count = ctx;
    assert(seq == ++*count);
    return true;
}

// A write that fails mid-record (file size limit here, ENOSPC in the field)
// must leave no bytes behind and the next append exactly at the old end.
static void test_failed_append(void)
{
    char path[] = "/tmp/semfs-walf-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0 && close(fd) == 0 && unlink(path) == 0);
    SfWal wal;
    assert(sf_wal_open(&wal, path, true, true));
    assert(sf_wal_append(&wal, SF_WAL_PUT, "a", 1, "1", 1, NULL));
    static uint8_t big[4096];
    struct rlimit saved, small;
    assert(getrlimit(RLIMIT_FSIZE, &saved) == 0);
    small = saved;
    small.rlim_cur = (rlim_t)wal.valid_end + 100;
#ifdef SIGXFSZ
    void (*old)(int) = signal(SIGXFSZ, SIG_IGN); // EFBIG instead of a kill
#endif
    // Cygwin 2.5 refuses the limit (EINVAL), others may not enforce it: then
    // the append simply succeeds.
    bool limited = setrlimit(RLIMIT_FSIZE, &small) == 0;
    bool failed = !sf_wal_append(&wal, SF_WAL_PUT, "b", 1, big, sizeof big,
                                 NULL);
    assert(limited || !failed);
    if (limited)
        assert(setrlimit(RLIMIT_FSIZE, &saved) == 0);
#ifdef SIGXFSZ
    signal(SIGXFSZ, old);
#endif
    assert(sf_wal_append(&wal, SF_WAL_PUT, "c", 1, "3", 1, NULL));
    assert(sf_wal_close(&wal));
    assert(sf_wal_open(&wal, path, false, false));
    unsigned count = 0;
    assert(sf_wal_scan(&wal, count_records, &count) &&
           count == (failed ? 2u : 3u));
    expect_value(&wal, count, "3");
    assert(sf_wal_close(&wal) && unlink(path) == 0);
}

static bool check_big(void *ctx, unsigned op, uint64_t seq, unsigned version,
                      const SfStamp *stamp, const uint8_t *key, size_t key_len,
                      const uint8_t *value, size_t value_len, uint64_t offset,
                      uint32_t record_len)
{
    (void)version, (void)stamp, (void)offset, (void)record_len;
    unsigned *count = ctx;
    assert(op == SF_WAL_PUT && seq == ++*count && key_len == 1 && *key == 'b');
    assert(value_len == SF_WAL_VALUE_MAX - 777 * seq);
    for (size_t i = 0; i < value_len; i++)
        assert(value[i] == (uint8_t)(i * 7 + seq));
    return true;
}

// Replay reads through a window of a few hundred KiB: records of odd sizes
// cross its edge, and a torn tail far past it must still be found.
static void test_window(void)
{
    char path[] = "/tmp/semfs-walw-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0 && close(fd) == 0 && unlink(path) == 0);
    static uint8_t value[SF_WAL_VALUE_MAX];
    SfWal wal;
    assert(sf_wal_open(&wal, path, true, true));
    for (uint64_t seq = 1; seq <= 20; seq++) {
        size_t len = SF_WAL_VALUE_MAX - 777 * (size_t)seq;
        for (size_t i = 0; i < len; i++)
            value[i] = (uint8_t)(i * 7 + seq);
        uint64_t got = 0;
        assert(sf_wal_append(&wal, SF_WAL_PUT, "b", 1, value, len, &got) &&
               got == seq);
    }
    uint64_t good_size = wal.valid_end;
    assert(sf_wal_close(&wal));
    // Crash zero-fill after the last record: torn, so repair cuts it off.
    memset(value, 0, 40);
    int raw = open(path, O_WRONLY | O_APPEND);
    assert(raw >= 0 && write(raw, value, 40) == 40 && close(raw) == 0);
    assert(!sf_wal_open(&wal, path, false, false));
    assert(sf_wal_open(&wal, path, false, true) && wal.valid_end == good_size);
    unsigned count = 0;
    assert(sf_wal_scan(&wal, check_big, &count) && count == 20);
    // Readers at different seqs, interleaved (each sync link has a cursor),
    // then a truncate that must drop every cursor past the cut.
    static uint8_t record[SF_WAL_RECORD_MAX];
    size_t len = 0;
    uint64_t seq = 0;
    for (uint64_t i = 1; i <= 20; i++)
        for (unsigned r = 0; r < 3; r++) {
            uint64_t want = r == 0 ? i : r == 1 ? 21 - i : 1 + (i * 7) % 20;
            assert(sf_wal_read(&wal, want, record, sizeof record, &len));
            assert(sf_wal_parse_record(record, len, NULL, &seq, NULL, NULL,
                                       NULL, NULL) && seq == want);
        }
    assert(sf_wal_truncate(&wal, 11) && wal.next_seq == 11);
    assert(!sf_wal_read(&wal, 15, record, sizeof record, &len));
    assert(sf_wal_read(&wal, 10, record, sizeof record, &len) &&
           sf_wal_parse_record(record, len, NULL, &seq, NULL, NULL, NULL,
                               NULL) && seq == 10);
    assert(sf_wal_close(&wal) && unlink(path) == 0);
}

static void write_bytes(const char *path, const uint8_t *bytes, size_t len)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    assert(fd >= 0 && write(fd, bytes, len) == (ssize_t)len && close(fd) == 0);
}

static size_t read_bytes(const char *path, uint8_t *bytes, size_t cap)
{
    int fd = open(path, O_RDONLY);
    assert(fd >= 0);
    ssize_t n = read(fd, bytes, cap);
    assert(n >= 0 && (size_t)n < cap && close(fd) == 0);
    return (size_t)n;
}

// Every record shape (v1/v2, meta, RETIRE, a value crossing a 512-byte
// sector); ends[i] is the file size after record i + 1.
enum { SHAPES = 7 };
static size_t build_shapes(const char *path, uint64_t *ends, uint8_t *bytes,
                           size_t capacity)
{
    static uint8_t value[700];
    for (size_t i = 0; i < sizeof value; i++)
        value[i] = (uint8_t)(i * 13 + 1);
    const uint8_t cut[12] = {0, 0, 0, 42, 0, 0, 0, 0, 0, 0, 0, 3};
    SfStamp ident = {7, 0, 0}, put = {7, 1, 1}, noop = {9, 1, 2},
            retire = {7, 2, 3};
    SfWal wal;
    assert(sf_wal_open(&wal, path, true, true));
    assert(sf_wal_append(&wal, SF_WAL_PUT, "pa", 2, "1", 1, NULL));
    ends[0] = wal.valid_end;
    assert(sf_wal_append_stamped(&wal, &ident, SF_WAL_IDENT, NULL, 0, NULL, 0,
                                 NULL));
    ends[1] = wal.valid_end;
    assert(sf_wal_append_stamped(&wal, &put, SF_WAL_PUT, "pk", 2, value,
                                 sizeof value, NULL));
    ends[2] = wal.valid_end;
    assert(sf_wal_append(&wal, SF_WAL_DELETE, "pa", 2, NULL, 0, NULL));
    ends[3] = wal.valid_end;
    assert(sf_wal_append_stamped(&wal, &noop, SF_WAL_NOOP, NULL, 0, NULL, 0,
                                 NULL));
    ends[4] = wal.valid_end;
    assert(sf_wal_append_stamped(&wal, &retire, SF_WAL_RETIRE, NULL, 0, cut,
                                 sizeof cut, NULL));
    ends[5] = wal.valid_end;
    assert(sf_wal_append(&wal, SF_WAL_PUT, "pz", 2, "last", 4, NULL));
    ends[6] = wal.valid_end;
    assert(sf_wal_close(&wal));
    int fd = open(path, O_RDONLY);
    assert(fd >= 0 && ends[6] <= capacity &&
           read(fd, bytes, (size_t)ends[6]) == (ssize_t)ends[6] &&
           close(fd) == 0);
    return (size_t)ends[6];
}

// Records wholly inside the first len bytes.
static unsigned whole_records(const uint64_t *ends, size_t len)
{
    unsigned k = 0;
    while (k < SHAPES && ends[k] <= len)
        k++;
    return k;
}

// Repair kept exactly k records, and the log takes appends again.
static void expect_repaired(const char *path, const uint64_t *ends, unsigned k)
{
    SfWal wal;
    assert(sf_wal_open(&wal, path, false, true));
    assert(wal.next_seq == k + 1 && wal.valid_end == (k ? ends[k - 1] : 0));
    struct stat st;
    assert(stat(path, &st) == 0 && (uint64_t)st.st_size == wal.valid_end);
    assert(sf_wal_append(&wal, SF_WAL_PUT, "pn", 2, "new", 3, NULL));
    assert(sf_wal_close(&wal));
    assert(sf_wal_open(&wal, path, false, false) && wal.next_seq == k + 2);
    unsigned count = 0;
    assert(sf_wal_scan(&wal, count_records, &count) && count == k + 1);
    expect_value(&wal, k + 1, "new");
    assert(sf_wal_close(&wal));
}

// Power loss at every byte of an append: the file ends there (size not yet
// grown further) or keeps its size with zeros from there on (extent
// allocated, data never written). Both shapes repair to the whole records
// before the cut, and the log accepts appends after it.
static void test_crash_every_byte(void)
{
    char path[] = "/tmp/semfs-walc-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0 && close(fd) == 0 && unlink(path) == 0);
    static uint8_t bytes[2048], damaged[2048];
    uint64_t ends[SHAPES];
    size_t size = build_shapes(path, ends, bytes, sizeof bytes);
    SfWal wal;
    for (size_t cut = 0; cut <= size; cut++) {
        unsigned k = whole_records(ends, cut);
        write_bytes(path, bytes, cut);
        bool boundary = cut == (k ? ends[k - 1] : 0);
        // Without repair only a clean record boundary opens.
        assert(sf_wal_open(&wal, path, false, false) == boundary);
        if (boundary)
            assert(sf_wal_close(&wal));
        expect_repaired(path, ends, k);

        memcpy(damaged, bytes, cut);
        memset(damaged + cut, 0, size - cut);
        write_bytes(path, damaged, size);
        // A record whose cut-off bytes were zero anyway is still whole.
        while (k < SHAPES && !memcmp(damaged, bytes, (size_t)ends[k]))
            k++;
        expect_repaired(path, ends, k);
    }
    assert(unlink(path) == 0);
}

static void put_be32(uint8_t *p, uint32_t value)
{
    for (unsigned i = 0; i < 4; i++)
        p[i] = (uint8_t)(value >> (24 - 8 * i));
}

// A flipped bit anywhere in a record that has records after it is
// corruption: open fails and the file keeps every byte, even when the flip
// lands in a length field and makes the record run past EOF. In the last
// record a flip may read as a torn append: then only that record goes.
static void test_bit_flips(void)
{
    char path[] = "/tmp/semfs-walb-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0 && close(fd) == 0 && unlink(path) == 0);
    static uint8_t bytes[2048], damaged[2048];
    uint64_t ends[SHAPES];
    size_t size = build_shapes(path, ends, bytes, sizeof bytes);
    SfWal wal;
    struct stat st;
    const uint8_t masks[] = {0x01, 0x10, 0x80};
    for (size_t at = 0; at < size; at++)
        for (unsigned m = 0; m < sizeof masks; m++) {
            memcpy(damaged, bytes, size);
            damaged[at] ^= masks[m];
            write_bytes(path, damaged, size);
            assert(!sf_wal_open(&wal, path, false, false));
            bool last = at >= ends[SHAPES - 2];
            if (sf_wal_open(&wal, path, false, true)) {
                assert(last && wal.valid_end == ends[SHAPES - 2]);
                assert(sf_wal_close(&wal));
            } else {
                assert(stat(path, &st) == 0 && (uint64_t)st.st_size == size);
            }
        }
    // Length fields stretched so a middle record ends exactly at EOF, or
    // past it: the records swallowed by the bad length are still there.
    for (unsigned r = 0; r + 1 < SHAPES; r++) {
        uint64_t start = r ? ends[r - 1] : 0;
        if (bytes[start + 5] == SF_WAL_RETIRE ||
            bytes[start + 5] == SF_WAL_NOOP || bytes[start + 5] == SF_WAL_IDENT)
            continue; // fixed lengths: a stretched one fails to parse
        uint32_t key_len = 2;
        uint32_t header = bytes[start + 4] == 1 ? SF_WAL_HEADER
                                                : SF_WAL_HEADER_V2;
        uint32_t to_eof = (uint32_t)(size - start) - header - key_len;
        uint32_t lens[] = {to_eof, to_eof + 1, to_eof + 4096};
        for (unsigned i = 0; i < 3; i++) {
            memcpy(damaged, bytes, size);
            put_be32(damaged + start + 20, lens[i]);
            write_bytes(path, damaged, size);
            assert(!sf_wal_open(&wal, path, false, true));
            assert(stat(path, &st) == 0 && (uint64_t)st.st_size == size);
        }
    }
    assert(unlink(path) == 0);
}

// A torn append whose value holds a whole record copied from another WAL
// (a backup stored in semfs) is still a torn append. A complete last record
// with a damaged length is not: it fails instead of being cut.
static void test_torn_holds_wal(void)
{
    char path[] = "/tmp/semfs-walh-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0 && close(fd) == 0 && unlink(path) == 0);
    SfWal wal;
    static uint8_t other[4096], value[400];
    assert(sf_wal_open(&wal, path, true, true));
    for (unsigned i = 0; i < 100; i++)
        assert(sf_wal_append(&wal, SF_WAL_PUT, "pk", 2, "v", 1, NULL));
    assert(sf_wal_close(&wal));
    size_t size = read_bytes(path, other, sizeof other), rec = 28 + 2 + 1;
    assert(unlink(path) == 0);
    memset(value, 'z', sizeof value);
    memcpy(value + 10, other + size - rec, rec); // seq 100
    assert(sf_wal_open(&wal, path, true, true));
    for (unsigned i = 0; i < 3; i++)
        assert(sf_wal_append(&wal, SF_WAL_PUT, "pa", 2, "x", 1, NULL));
    uint64_t good = wal.valid_end;
    assert(sf_wal_append(&wal, SF_WAL_PUT, "pf", 2, value, sizeof value, NULL));
    uint64_t full = wal.valid_end;
    assert(sf_wal_close(&wal));
    static uint8_t bytes[4096];
    assert(read_bytes(path, bytes, sizeof bytes) == full);
    write_bytes(path, bytes, (size_t)full - 100);
    assert(sf_wal_open(&wal, path, false, true) && wal.valid_end == good);
    assert(sf_wal_close(&wal));
    // Whole last record, value length grown or shrunk by one bit.
    for (uint32_t flip = 1; flip <= 256; flip <<= 1) {
        memcpy(other, bytes, (size_t)full);
        put_be32(other + good + 20, (uint32_t)sizeof value ^ flip);
        write_bytes(path, other, (size_t)full);
        assert(!sf_wal_open(&wal, path, false, true));
        struct stat st;
        assert(stat(path, &st) == 0 && (uint64_t)st.st_size == full);
    }
    // Same for a value longer than any key may be: the value length bound,
    // not the key one, decides whether the damaged length could be real.
    static uint8_t big[1500];
    memset(big, 'b', sizeof big);
    write_bytes(path, bytes, (size_t)good);
    assert(sf_wal_open(&wal, path, false, true));
    assert(sf_wal_append(&wal, SF_WAL_PUT, "pf", 2, big, sizeof big, NULL));
    full = wal.valid_end;
    assert(sf_wal_close(&wal));
    assert(read_bytes(path, bytes, sizeof bytes) == full);
    put_be32(bytes + good + 20, (uint32_t)sizeof big ^ 1);
    write_bytes(path, bytes, (size_t)full);
    assert(!sf_wal_open(&wal, path, false, true));
    struct stat st;
    assert(stat(path, &st) == 0 && (uint64_t)st.st_size == full);
    assert(unlink(path) == 0);
}

// A short file that is no log is refused, not taken for a torn append and
// cut to nothing. What a torn append can leave is still repaired.
static void test_foreign_file(void)
{
    static const struct {
        const char *text;
        size_t len;
        bool ours;
    } cases[] = {
        {"pay rent friday", 15, false},
        {"S", 1, true},
        {"SFW", 3, true},
        {"SFX1", 4, false},
        {"SF\0\0\0\0\0\0", 8, true},
        {"\0\0\0\0\0\0\0\0", 8, true},
        {"\0\0\0\0note", 8, false},
        {"exactly-twenty-eight-bytes!!", 28, false},
        {"exactly-twenty-eight-bytes!!\0\0\0\0", 32, false},
    };
    char path[] = "/tmp/semfs-foreign-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0 && close(fd) == 0);
    for (unsigned i = 0; i < sizeof cases / sizeof *cases; i++) {
        SfWal wal;
        write_bytes(path, (const uint8_t *)cases[i].text, cases[i].len);
        assert(sf_wal_open(&wal, path, true, true) == cases[i].ours);
        struct stat st;
        assert(stat(path, &st) == 0 &&
               (size_t)st.st_size == (cases[i].ours ? 0 : cases[i].len));
        if (cases[i].ours)
            assert(sf_wal_close(&wal));
    }
    assert(unlink(path) == 0);
}

// After a failed fsync the kernel may have dropped the data and call the next
// one good: the log takes no more writes and never reports it synced.
static void test_failed_sync(void)
{
    char path[] = "/tmp/semfs-sync-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0 && close(fd) == 0 && unlink(path) == 0);
    SfWal wal;
    assert(sf_wal_open(&wal, path, true, true));
    // A stamped version without a stamp would log uninitialised bytes.
    assert(!sf_wal_append_version(&wal, 2, NULL, SF_WAL_PUT, "pa", 2, "1", 1,
                                  NULL));
    append_text(&wal, SF_WAL_PUT, "pa", "1", 1);
    int real = wal.fd, broken[2];
    assert(pipe(broken) == 0);
    assert(close(broken[0]) == 0 && close(broken[1]) == 0);
    wal.fd = broken[1]; // closed: fsync of an open pipe works in Cygwin 2.5
    assert(!sf_wal_sync(&wal));
    wal.fd = real;
    assert(!sf_wal_sync(&wal) && wal.synced_end == 0);
    assert(!sf_wal_append(&wal, SF_WAL_PUT, "pb", 2, "2", 1, NULL));
    assert(sf_wal_close(&wal) && sf_wal_open(&wal, path, false, true));
    append_text(&wal, SF_WAL_PUT, "pb", "2", 2);
    assert(sf_wal_sync(&wal) && sf_wal_close(&wal) && unlink(path) == 0);
}

// A whole record whose length now runs past EOF, followed by a whole copy of
// an earlier record: the copy is where the damaged record really ends, so it
// is corruption even though the copy's seq is old. Nothing is cut.
static void test_damaged_length_before_old_copy(void)
{
    char path[] = "/tmp/semfs-walo-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0 && close(fd) == 0 && unlink(path) == 0);
    SfWal wal;
    assert(sf_wal_open(&wal, path, true, true));
    uint64_t ends[4];
    for (unsigned i = 0; i < 4; i++) {
        assert(sf_wal_append(&wal, SF_WAL_PUT, "pk", 2, "value", 5, NULL));
        ends[i] = wal.valid_end;
    }
    assert(sf_wal_close(&wal));
    static uint8_t bytes[512], damaged[512];
    size_t size = read_bytes(path, bytes, sizeof bytes);
    assert(size == ends[3]);
    memcpy(bytes + size, bytes + ends[0], (size_t)(ends[1] - ends[0])); // seq 2
    size += (size_t)(ends[1] - ends[0]);
    uint32_t to_eof = (uint32_t)(size - ends[2]) - SF_WAL_HEADER - 2;
    uint32_t lens[] = {to_eof, to_eof + 1, to_eof + 4096};
    for (unsigned i = 0; i < 3; i++) {
        memcpy(damaged, bytes, size);
        put_be32(damaged + ends[2] + 20, lens[i]); // seq 4's value length
        write_bytes(path, damaged, size);
        assert(!sf_wal_open(&wal, path, false, true));
        struct stat st;
        assert(stat(path, &st) == 0 && (uint64_t)st.st_size == size);
    }
    assert(unlink(path) == 0);
}

// The record CRC is CRC-32 as zlib.crc32 computes it, over the record minus
// its CRC field: a log must read back on any build. Values from Python's zlib.
static void test_known_crc(void)
{
    char path[] = "/tmp/semfs-walk-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0 && close(fd) == 0 && unlink(path) == 0);
    static uint8_t value[2048], rec[4096];
    for (size_t i = 0; i < sizeof value; i++)
        value[i] = (uint8_t)(i / 8); // each byte value at each slice position
    SfWal wal;
    size_t len = 0;
    assert(sf_wal_open(&wal, path, true, true));
    assert(sf_wal_append(&wal, SF_WAL_PUT, "pk", 2, value, sizeof value, NULL));
    SfStamp stamp = {7, 1, 1};
    assert(sf_wal_append_stamped(&wal, &stamp, SF_WAL_PUT, "pk", 2, "v2", 2,
                                 NULL));
    assert(sf_wal_read(&wal, 1, rec, sizeof rec, &len) && len == 2078);
    assert(!memcmp(rec + 24, "\x6e\xa3\x89\xfc", 4));
    assert(sf_wal_read(&wal, 2, rec, sizeof rec, &len) && len == 52);
    assert(!memcmp(rec + 24, "\x56\x72\xb0\xbc", 4));
    assert(sf_wal_parse_record(rec, len, NULL, NULL, NULL, NULL, NULL, NULL));
    // An unknown version is refused even when its CRC matches.
    static uint8_t covered[4096];
    rec[4] = 4;
    memcpy(covered, rec, 24);
    memcpy(covered + 24, rec + 28, len - 28);
    put_be32(rec + 24, sf_wal_crc32(covered, len - 4));
    assert(!sf_wal_parse_record(rec, len, NULL, NULL, NULL, NULL, NULL, NULL));
    assert(sf_wal_close(&wal) && unlink(path) == 0);
}

// The file changed under an open WAL (another tool, bit rot): reads fail
// instead of returning bad bytes, and the next open still sees the damage.
static void test_changed_under_us(void)
{
    char path[] = "/tmp/semfs-walx-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0 && close(fd) == 0 && unlink(path) == 0);
    SfWal wal;
    assert(sf_wal_open(&wal, path, true, true));
    for (unsigned i = 0; i < 3; i++)
        assert(sf_wal_append(&wal, SF_WAL_PUT, "k", 1, "abc", 3, NULL));
    static uint8_t record[SF_WAL_RECORD_MAX];
    size_t len = 0;
    // Records are 32 bytes. Cut to 40: reads past the cut fail.
    assert(truncate(path, 40) == 0);
    assert(!sf_wal_read(&wal, 3, record, sizeof record, &len));
    assert(sf_wal_close(&wal));
    // Record 1 whole, then a cut record: torn, repaired to 32.
    assert(sf_wal_open(&wal, path, false, true) && wal.valid_end == 32);
    assert(sf_wal_read(&wal, 1, record, sizeof record, &len) && len == 32);
    assert(!sf_wal_read(&wal, 1, record, 31, &len)); // buffer too small
    assert(!sf_wal_read(&wal, 0, record, sizeof record, &len));
    assert(!sf_wal_read(&wal, 2, record, sizeof record, &len));
    for (unsigned i = 0; i < 2; i++)
        assert(sf_wal_append(&wal, SF_WAL_PUT, "k", 1, "abc", 3, NULL));
    assert(sf_wal_close(&wal));
    // A byte of record 2 rots after open validated the log.
    assert(sf_wal_open(&wal, path, false, false));
    int raw = open(path, O_RDWR);
    uint8_t byte = 'X';
    assert(raw >= 0 && pwrite(raw, &byte, 1, 2 * 32 - 1) == 1 &&
           close(raw) == 0);
    assert(!sf_wal_read(&wal, 2, record, sizeof record, &len)); // bad CRC
    assert(!sf_wal_scan(&wal, NULL, NULL));
    assert(sf_wal_close(&wal));
    assert(!sf_wal_open(&wal, path, false, true));
    struct stat st;
    assert(stat(path, &st) == 0 && st.st_size == 96 && unlink(path) == 0);
    // A header that rots after open stops a truncate: it must not cut the
    // log at an offset it never found.
    assert(sf_wal_open(&wal, path, true, true));
    for (unsigned i = 0; i < 3; i++)
        assert(sf_wal_append(&wal, SF_WAL_PUT, "k", 1, "abc", 3, NULL));
    assert(sf_wal_close(&wal) && sf_wal_open(&wal, path, false, false));
    raw = open(path, O_RDWR);
    assert(raw >= 0 && pwrite(raw, &byte, 1, 0) == 1 && close(raw) == 0);
    assert(!sf_wal_truncate(&wal, 2));
    assert(sf_wal_close(&wal));
    assert(stat(path, &st) == 0 && st.st_size == 96 && unlink(path) == 0);
}

// Read positions remembered before a truncate do not survive it: records
// appended after it sit at other offsets.
static void test_truncate_then_read(void)
{
    char path[] = "/tmp/semfs-walr-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0 && close(fd) == 0 && unlink(path) == 0);
    SfWal wal;
    assert(sf_wal_open(&wal, path, true, true));
    for (unsigned i = 0; i < 6; i++)
        assert(sf_wal_append(&wal, SF_WAL_PUT, "k", 1, "abc", 3, NULL));
    expect_value(&wal, 5, "abc"); // a read position at seq 5, offset 128
    assert(sf_wal_truncate(&wal, 3) && wal.valid_end == 64);
    for (unsigned i = 0; i < 6; i++)
        assert(sf_wal_append(&wal, SF_WAL_PUT, "k", 1, "abcdefgh", 8, NULL));
    expect_value(&wal, 6, "abcdefgh");
    assert(sf_wal_close(&wal) && unlink(path) == 0);
}

// A process holds at most 16 WALs; the same file never twice (one close
// would drop the POSIX lock of the other).
static void test_held_limit(void)
{
    char paths[17][32];
    SfWal wals[17];
    for (unsigned i = 0; i < 17; i++) {
        strcpy(paths[i], "/tmp/semfs-walh-XXXXXX");
        int fd = mkstemp(paths[i]);
        assert(fd >= 0 && close(fd) == 0);
    }
    for (unsigned i = 0; i < 16; i++)
        assert(sf_wal_open(&wals[i], paths[i], false, false));
    assert(!sf_wal_open(&wals[16], paths[16], false, false));
    SfWal again;
    assert(sf_wal_close(&wals[3]) && sf_wal_open(&wals[16], paths[16], false, false));
    assert(!sf_wal_open(&again, paths[16], false, false));
    // Seq exhaustion fails closed, also after a reopen.
    wals[16].next_seq = UINT64_MAX - 1;
    uint64_t seq = 0;
    assert(sf_wal_append(&wals[16], SF_WAL_PUT, "k", 1, NULL, 0, &seq) &&
           seq == UINT64_MAX - 1);
    assert(!sf_wal_append(&wals[16], SF_WAL_PUT, "k", 1, NULL, 0, NULL));
    assert(sf_wal_close(&wals[16]));
    assert(sf_wal_open(&wals[16], paths[16], false, false) &&
           wals[16].next_seq == UINT64_MAX);
    assert(!sf_wal_append(&wals[16], SF_WAL_PUT, "k", 1, NULL, 0, NULL));
    for (unsigned i = 0; i < 17; i++) {
        if (i != 3)
            assert(sf_wal_close(&wals[i]));
        assert(unlink(paths[i]) == 0);
    }
    // Closed or missing handles refuse every call.
    assert(!sf_wal_open(NULL, paths[0], true, true) &&
           !sf_wal_open(&again, NULL, true, true));
    assert(!sf_wal_append(&again, SF_WAL_PUT, "k", 1, NULL, 0, NULL));
    assert(!sf_wal_scan(&again, NULL, NULL) && !sf_wal_scan(NULL, NULL, NULL));
    assert(!sf_wal_sync(&again) && !sf_wal_truncate(&again, 1));
    assert(sf_wal_close(&again) && !sf_wal_close(NULL));
}

#ifndef _WIN32
static int lowest_free_fd(void)
{
    int fd = open("/dev/null", O_RDONLY);
    assert(fd >= 0 && close(fd) == 0);
    return fd;
}
#endif

static void test_sync_dir(void)
{
    assert(sf_wal_sync_dir("/tmp/semfs-no-such-file")); // /tmp exists
    assert(sf_wal_sync_dir("/top-level-name"));        // "/"
    assert(sf_wal_sync_dir("relative-name"));          // "."
    assert(!sf_wal_sync_dir("/tmp/semfs-no-such-dir/x"));
    static char deep[5000];
    memset(deep, 'd', sizeof deep - 1);
    deep[0] = '/';
    deep[sizeof deep - 3] = '/';
    assert(!sf_wal_sync_dir(deep)); // directory name over 4095 bytes
    deep[sizeof deep - 3] = 'd';
    deep[4096] = '/';
    assert(!sf_wal_sync_dir(deep)); // exactly 4096 bytes: no room for the NUL
#ifndef _WIN32
    // The directory fd is closed again, also when it is fd 0 (stdin closed).
    int free_fd = lowest_free_fd();
    assert(sf_wal_sync_dir("/tmp/x") && lowest_free_fd() == free_fd);
    int saved = dup(0);
    if (saved >= 0)
        assert(close(0) == 0);
    assert(sf_wal_sync_dir("/tmp/x"));
    assert(fcntl(0, F_GETFD) < 0 && errno == EBADF);
    if (saved >= 0)
        assert(dup2(saved, 0) == 0 && close(saved) == 0);
    // A new WAL whose directory cannot be opened for the sync is refused,
    // and its fd is not left open (root, and an administrator in Cygwin,
    // open it whatever the mode: skip).
    char dir[] = "/tmp/semfs-wald-XXXXXX", file[64];
    int tmp_fd = mkstemp(dir);
    assert(tmp_fd >= 0 && close(tmp_fd) == 0 && unlink(dir) == 0);
    assert(mkdir(dir, 0300) == 0);
    snprintf(file, sizeof file, "%s/w", dir);
    SfWal wal;
    int probe = open(dir, O_RDONLY);
    if (probe >= 0) {
        assert(close(probe) == 0);
    } else {
        assert(!sf_wal_open(&wal, file, true, true));
        assert(lowest_free_fd() == free_fd);
    }
    (void)unlink(file);
    assert(chmod(dir, 0700) == 0 && rmdir(dir) == 0);
#endif
}

static bool keep_all(void *ctx, unsigned version, unsigned op,
                     const SfStamp *stamp, const uint8_t *key, size_t key_len)
{
    (void)ctx;
    (void)version;
    (void)op;
    (void)stamp;
    (void)key;
    (void)key_len;
    return true;
}

// Compaction needs a keep callback, reports a copy it could not finish (and
// removes it), and only an open copy can replace the log.
static void test_compact_edges(void)
{
    char path[] = "/tmp/semfs-walp-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0 && close(fd) == 0 && unlink(path) == 0);
    char side[64];
    snprintf(side, sizeof side, "%s.new", path);
    SfWal wal, out;
    assert(sf_wal_open(&wal, path, true, true));
    static uint8_t big[4096];
    for (uint64_t i = 1; i <= 4; i++) {
        SfStamp stamp = {7, i, i};
        assert(sf_wal_append_stamped(&wal, &stamp, SF_WAL_PUT, "pk", 2, big,
                                     sizeof big, NULL));
    }
    struct stat st;
    assert(!sf_wal_compact_to(&wal, side, NULL, NULL, &out));
    assert(lstat(side, &st) != 0);
    struct rlimit saved, small;
    assert(getrlimit(RLIMIT_FSIZE, &saved) == 0);
    small = saved;
    small.rlim_cur = 6000; // the copy (4 x 4146 bytes) cannot finish
#ifdef SIGXFSZ
    void (*old)(int) = signal(SIGXFSZ, SIG_IGN);
#endif
    bool limited = setrlimit(RLIMIT_FSIZE, &small) == 0;
    bool copied = sf_wal_compact_to(&wal, side, keep_all, NULL, &out);
    if (limited)
        assert(setrlimit(RLIMIT_FSIZE, &saved) == 0);
#ifdef SIGXFSZ
    signal(SIGXFSZ, old);
#endif
    assert(copied == !limited);
    if (copied)
        assert(sf_wal_close(&out) && unlink(side) == 0);
    assert(lstat(side, &st) != 0);
    assert(sf_wal_compact_to(&wal, side, keep_all, NULL, &out));
    assert(sf_wal_close(&out));
    assert(!sf_wal_replace(&wal, &out, side, path));
    assert(stat(side, &st) == 0 && unlink(side) == 0);
    assert(sf_wal_close(&wal) && unlink(path) == 0);
}

// v3 records share the 48-byte header with version byte 3; an old v2-only
// parser refuses that byte and, because the origin is never 0, treats it as
// corruption rather than a torn tail (nothing is truncated). Torn v3 tails
// still repair like v2 ones.
static void test_v3_records(void)
{
    char path[] = "/tmp/semfs-walv3-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0 && close(fd) == 0 && unlink(path) == 0);
    SfWal wal;
    assert(sf_wal_open(&wal, path, true, true));
    SfStamp stamp = {7, 1, 1};
    static uint8_t value[10];
    memset(value, 'v', sizeof value);
    uint64_t seq = 0;
    assert(sf_wal_append_version(&wal, 3, &stamp, SF_WAL_PUT, "p/x", 3, value,
                                 sizeof value, &seq) &&
           seq == 1);
    // DELETE takes no value or a 20-byte base stamp.
    assert(!sf_wal_append_version(&wal, 3, &stamp, SF_WAL_DELETE, "p/x", 3,
                                  value, sizeof value, NULL));
    static uint8_t base[20];
    memset(base, 0x11, sizeof base);
    assert(sf_wal_append_version(&wal, 3, &stamp, SF_WAL_DELETE, "p/x", 3,
                                 base, sizeof base, &seq) &&
           seq == 2);
    static uint8_t record[SF_WAL_RECORD_MAX];
    size_t len = 0;
    assert(sf_wal_read(&wal, 1, record, sizeof record, &len) &&
           len == SF_WAL_HEADER_V2 + 3 + sizeof value && record[4] == 3 &&
           (record[28] | record[29] | record[30] | record[31]) != 0);
    unsigned op = 0;
    assert(sf_wal_parse_record(record, len, &op, NULL, NULL, NULL, NULL,
                               NULL) &&
           op == SF_WAL_PUT);
    assert(sf_wal_close(&wal));
    assert(sf_wal_open(&wal, path, false, false) && wal.next_seq == 3);
    assert(sf_wal_close(&wal));

    // Torn v3 tail: refuse without repair, cut with repair.
    off_t end = 0;
    {
        SfWal raw;
        assert(sf_wal_open(&raw, path, false, false));
        end = lseek(raw.fd, 0, SEEK_END);
        assert(sf_wal_close(&raw));
    }
    assert(end > 5);
    fd = open(path, O_WRONLY);
    assert(fd >= 0 && ftruncate(fd, end - 5) == 0 && close(fd) == 0);
    assert(!sf_wal_open(&wal, path, false, false));
    assert(sf_wal_open(&wal, path, false, true) && wal.next_seq == 2);
    assert(sf_wal_close(&wal));
    assert(unlink(path) == 0);
}

int main(void)
{
    test_changed_under_us();
    test_v3_records();
    test_held_limit();
    test_sync_dir();
    test_truncate_then_read();
    test_compact_edges();
    test_crash_every_byte();
    test_bit_flips();
    test_torn_holds_wal();
    test_foreign_file();
    test_failed_sync();
    test_damaged_length_before_old_copy();
    test_known_crc();
    test_window();
    test_read_window();
    test_failed_append();
    char path[] = "/tmp/semfs-wal-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0);
    assert(close(fd) == 0);
    assert(unlink(path) == 0);

    SfWal wal;
    assert(!sf_wal_open(&wal, "/tmp/semfs-wal-missing-file", false, false));
    assert(sf_wal_open(&wal, path, true, true));
    assert(!sf_wal_append(&wal, 9, "x", 1, "y", 1, NULL));
    assert(!sf_wal_append(&wal, SF_WAL_PUT, "", 0, NULL, 0, NULL));
    assert(!sf_wal_append(&wal, SF_WAL_DELETE, "x", 1, "y", 1, NULL));
    assert(!sf_wal_append(&wal, SF_WAL_PUT, "k", 1, "v",
                          SF_WAL_VALUE_MAX + 1, NULL));
    append_text(&wal, SF_WAL_PUT, "docs/readme", "hello", 1);
    uint8_t binary[4] = {0, 1, 2, 3};
    uint64_t seq = 0;
    assert(sf_wal_append(&wal, SF_WAL_PUT, "graph/node/1", 12, binary,
                         sizeof binary, &seq));
    assert(seq == 2);
    append_text(&wal, SF_WAL_DELETE, "docs/readme", NULL, 3);
    uint8_t empty = 0;
    assert(sf_wal_append(&wal, SF_WAL_PUT, "empty", 5, &empty, 0, &seq));
    assert(seq == 4);
    assert(sf_wal_sync(&wal));
    assert(sf_wal_close(&wal));

    assert(sf_wal_open(&wal, path, false, false));
    assert(wal.next_seq == 5 && wal.valid_end > SF_WAL_HEADER);
    Trace trace;
    memset(&trace, 0, sizeof trace);
    assert(sf_wal_scan(&wal, apply, &trace));
    assert(trace.count == 4);
    expect_record(&trace, 0, SF_WAL_PUT, 1, "docs/readme", "hello");
    assert(trace.key_len[1] == 12 && !memcmp(trace.value[1], binary, 4));
    expect_record(&trace, 2, SF_WAL_DELETE, 3, "docs/readme", "");
    assert(trace.op[3] == SF_WAL_PUT && trace.value_len[3] == 0);
    append_text(&wal, SF_WAL_PUT, "after", "ok", 5);
    assert(sf_wal_close(&wal));

    struct stat st;
    assert(stat(path, &st) == 0);
    uint64_t good_size = (uint64_t)st.st_size;

    int raw = open(path, O_WRONLY | O_APPEND);
    assert(raw >= 0);
    const uint8_t junk[7] = {'S', 'F', 'W', '1', 1, SF_WAL_PUT, 0};
    assert(write(raw, junk, sizeof junk) == (ssize_t)sizeof junk);
    assert(close(raw) == 0);
    assert(!sf_wal_open(&wal, path, false, false));
    assert(sf_wal_open(&wal, path, false, true));
    assert(wal.next_seq == 6 && wal.valid_end == good_size);
    memset(&trace, 0, sizeof trace);
    assert(sf_wal_scan(&wal, apply, &trace) && trace.count == 5);
    append_text(&wal, SF_WAL_PUT, "tail", "bad", 6);
    assert(sf_wal_close(&wal));

    assert(stat(path, &st) == 0 && (uint64_t)st.st_size > good_size);
    int flip = open(path, O_RDWR);
    assert(flip >= 0);
    assert(lseek(flip, (off_t)(st.st_size - 1), SEEK_SET) >= 0);
    uint8_t byte = 0;
    assert(read(flip, &byte, 1) == 1);
    byte ^= 0x80;
    assert(lseek(flip, (off_t)(st.st_size - 1), SEEK_SET) >= 0);
    assert(write(flip, &byte, 1) == 1);
    assert(close(flip) == 0);
    assert(!sf_wal_open(&wal, path, false, false));
    assert(sf_wal_open(&wal, path, false, true));
    assert(wal.next_seq == 6 && wal.valid_end == good_size);
    memset(&trace, 0, sizeof trace);
    assert(sf_wal_scan(&wal, apply, &trace) && trace.count == 5);
    assert(sf_wal_close(&wal));
    assert(stat(path, &st) == 0 && (uint64_t)st.st_size == good_size);

    // Crash zero-fill at the tail is repairable.
    raw = open(path, O_WRONLY | O_APPEND);
    assert(raw >= 0);
    const uint8_t zeros[64] = {0};
    assert(write(raw, zeros, sizeof zeros) == (ssize_t)sizeof zeros);
    assert(close(raw) == 0);
    assert(sf_wal_open(&wal, path, false, true));
    assert(wal.next_seq == 6 && wal.valid_end == good_size);
    // Torn record followed by unwritten (zero) extents, not at EOF: power
    // loss without fsync between appends. Repairable too.
    append_text(&wal, SF_WAL_PUT, "torn", "value-lost", 6);
    assert(sf_wal_close(&wal));
    raw = open(path, O_WRONLY | O_APPEND);
    assert(raw >= 0);
    assert(write(raw, zeros, sizeof zeros) == (ssize_t)sizeof zeros);
    assert(close(raw) == 0);
    raw = open(path, O_WRONLY); // pwrite ignores the offset under O_APPEND on Linux
    assert(raw >= 0);
    assert(pwrite(raw, zeros, 4, (off_t)good_size + SF_WAL_HEADER + 4) == 4);
    assert(close(raw) == 0);
    assert(sf_wal_open(&wal, path, false, true));
    assert(wal.next_seq == 6 && wal.valid_end == good_size);
    assert(sf_wal_close(&wal));

    // A damaged record in the middle is corruption: never truncated away.
    flip = open(path, O_RDWR);
    assert(flip >= 0);
    assert(lseek(flip, SF_WAL_HEADER + 1, SEEK_SET) >= 0);
    assert(read(flip, &byte, 1) == 1);
    byte ^= 0x01;
    assert(lseek(flip, SF_WAL_HEADER + 1, SEEK_SET) >= 0);
    assert(write(flip, &byte, 1) == 1);
    assert(close(flip) == 0);
    assert(!sf_wal_open(&wal, path, false, true));
    assert(stat(path, &st) == 0 && (uint64_t)st.st_size == good_size);
    assert(unlink(path) == 0);

    Trace bad;
    memset(&bad, 0, sizeof bad);
    assert(!sf_wal_open(&wal, path, false, false));
    test_v2();
    puts("wal tests passed");
    return bad.count;
}
