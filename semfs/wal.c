#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700 // glibc < 2.12 shows pread/mkstemp only with XSI
#ifdef __APPLE__
#define _DARWIN_C_SOURCE // F_FULLFSYNC is hidden under strict POSIX
#endif
#include "wal.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#ifdef _WIN32
#include "os.h"
#else
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>
#endif

// The Makefile sets _FILE_OFFSET_BITS=64; a build without it on a 32-bit
// system would wrap offsets at 2 GiB.
_Static_assert(sizeof(off_t) >= 8, "build with -D_FILE_OFFSET_BITS=64");

static const uint8_t magic[4] = {'S', 'F', 'W', '1'};

static uint16_t get16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] << 8 | p[1]);
}

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 |
           (uint32_t)p[2] << 8 | p[3];
}

static uint64_t get64(const uint8_t *p)
{
    return (uint64_t)get32(p) << 32 | get32(p + 4);
}

static void put16(uint8_t *p, uint16_t value)
{
    p[0] = (uint8_t)(value >> 8);
    p[1] = (uint8_t)value;
}

static void put32(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)(value >> 24);
    p[1] = (uint8_t)(value >> 16);
    p[2] = (uint8_t)(value >> 8);
    p[3] = (uint8_t)value;
}

static void put64(uint8_t *p, uint64_t value)
{
    put32(p, (uint32_t)(value >> 32));
    put32(p + 4, (uint32_t)value);
}

// Slicing-by-8 (Intel, Kounavis & Berry 2005): 8 table lookups per 8 bytes
// instead of 64 shift/xor steps. Bytes are combined explicitly, so the result
// is the same on any endianness and needs no unaligned loads.
static uint32_t crc_table[8][256];
static bool crc_ready; // shortcut: lazy init is racy only if two threads start at once

static void crc_init(void)
{
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t crc = i;
        for (unsigned bit = 0; bit < 8; bit++)
            crc = (crc >> 1) ^ (UINT32_C(0xedb88320) & (0u - (crc & 1u)));
        crc_table[0][i] = crc;
    }
    for (unsigned k = 1; k < 8; k++)
        for (uint32_t i = 0; i < 256; i++)
            crc_table[k][i] = (crc_table[k - 1][i] >> 8) ^
                              crc_table[0][crc_table[k - 1][i] & 0xff];
    crc_ready = true;
}

static uint32_t crc_update(uint32_t crc, const uint8_t *p, size_t len)
{
    if (!crc_ready)
        crc_init();
    const uint32_t(*t)[256] = (const uint32_t(*)[256])crc_table;
    for (; len >= 8; p += 8, len -= 8) {
        crc ^= (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
               (uint32_t)p[3] << 24;
        crc = t[7][crc & 0xff] ^ t[6][(crc >> 8) & 0xff] ^
              t[5][(crc >> 16) & 0xff] ^ t[4][crc >> 24] ^ t[3][p[4]] ^
              t[2][p[5]] ^ t[1][p[6]] ^ t[0][p[7]];
    }
    while (len--)
        crc = (crc >> 8) ^ t[0][(crc ^ *p++) & 0xff];
    return crc;
}

uint32_t sf_wal_crc32(const void *data, size_t len)
{
    uint32_t crc = UINT32_C(0xffffffff);
    crc = crc_update(crc, data, len);
    return ~crc;
}

// Covers everything but the crc field itself (bytes 24..27).
static uint32_t crc_record(const uint8_t *header, size_t header_len,
                           const uint8_t *key, size_t key_len,
                           const uint8_t *value, size_t value_len)
{
    uint32_t crc = UINT32_C(0xffffffff);
    crc = crc_update(crc, header, 24);
    crc = crc_update(crc, header + 28, header_len - 28);
    crc = crc_update(crc, key, key_len);
    if (value_len)
        crc = crc_update(crc, value, value_len);
    return ~crc;
}

typedef struct {
    unsigned op;
    size_t header_len;
    uint32_t key_len, value_len;
    uint64_t seq;
} Head;

// Validates the fixed part (first SF_WAL_HEADER bytes) of a v1 or v2 header.
static bool head_parse(const uint8_t *h, Head *out)
{
    unsigned version = h[4], op = h[5];
    uint32_t key_len = get32(h + 16), value_len = get32(h + 20);
    if (version != 1 && version != 2 && version != 3)
        return false;
    bool v3 = version == 3;
    bool data = op == SF_WAL_PUT || op == SF_WAL_DELETE ||
                (op == SF_WAL_RETIRE && !v3);
    bool meta = version == 2 && op >= SF_WAL_NOOP && op <= SF_WAL_HORIZON;
    bool v3noop = version == 3 && op == SF_WAL_NOOP;
    if (memcmp(h, magic, sizeof magic) || get16(h + 6) ||
        (!data && !meta && !v3noop) ||
        (v3 && op != SF_WAL_PUT && op != SF_WAL_DELETE && !v3noop) ||
        key_len > SF_WAL_KEY_MAX || value_len > SF_WAL_VALUE_MAX ||
        ((op == SF_WAL_PUT || op == SF_WAL_DELETE) && !key_len) ||
        ((meta || v3noop) && (key_len || value_len)) ||
        (op == SF_WAL_RETIRE && (version != 2 || key_len || value_len != 12)) ||
        (op == SF_WAL_DELETE &&
         (v3 ? (value_len != 0 && value_len != 20 && value_len != 40)
             : value_len != 0)) ||
        !get64(h + 8))
        return false;
    out->op = op;
    out->header_len = version == 1 ? SF_WAL_HEADER : SF_WAL_HEADER_V2;
    out->key_len = key_len;
    out->value_len = value_len;
    out->seq = get64(h + 8);
    return true;
}

void sf_wal_record_stamp(const uint8_t *record, SfStamp *stamp)
{
    if (record[4] == 1) {
        stamp->origin = 0;
        stamp->oseq = stamp->lamport = get64(record + 8);
    } else {
        stamp->origin = get32(record + 28);
        stamp->oseq = get64(record + 32);
        stamp->lamport = get64(record + 40);
    }
}

static bool read_at(int fd, void *buf, size_t len, uint64_t offset)
{
    uint8_t *p = buf;
    while (len) {
        ssize_t n = pread(fd, p, len, (off_t)offset);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0 || (size_t)n > len) // more than asked: broken pread
            return false;
        p += (size_t)n;
        len -= (size_t)n;
        offset += (uint64_t)n;
    }
    return true;
}

// One syscall per record in the common case; loops on short writes.
static bool write_iov(int fd, struct iovec *iov, int count)
{
    while (count) {
        ssize_t n = writev(fd, iov, count);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return false;
        size_t done = (size_t)n;
        while (count && done >= iov->iov_len) {
            done -= iov->iov_len;
            iov++;
            count--;
        }
        if (count) {
            iov->iov_base = (uint8_t *)iov->iov_base + done;
            iov->iov_len -= done;
        }
    }
    return true;
}

static bool all_zero(int fd, uint64_t offset, uint64_t size)
{
    uint8_t chunk[512];
    while (offset < size) {
        size_t len = size - offset < sizeof chunk ? (size_t)(size - offset)
                                                  : sizeof chunk;
        if (!read_at(fd, chunk, len, offset))
            return false;
        for (size_t i = 0; i < len; i++)
            if (chunk[i])
                return false;
        offset += len;
    }
    return true;
}

// Replay reads the log through one window: a pread per record cost 80% of
// replay time (two syscalls per record), so refill only when a record leaves it.
enum { SCAN_WINDOW = SF_WAL_RECORD_MAX + 256 * 1024 };

// Returns len bytes at offset; the caller has checked offset + len <= size.
static const uint8_t *scan_fetch(int fd, uint8_t *win, size_t cap,
                                 uint64_t *win_off, size_t *win_len,
                                 uint64_t size, uint64_t offset, size_t len)
{
    if (offset < *win_off || offset + len > *win_off + *win_len) {
        size_t want = size - offset < cap ? (size_t)(size - offset) : cap;
        if (!read_at(fd, win, want, offset))
            return NULL;
        *win_off = offset;
        *win_len = want;
    }
    return win + (offset - *win_off);
}

// sf_wal_read's window: sync reads in seq order, and a header pread plus a
// record pread per record were its main cost. Bytes below valid_end never
// change; open, truncate and close drop the window.
static struct {
    const SfWal *owner;
    uint64_t off;
    size_t len;
    uint8_t buf[SF_WAL_RECORD_MAX + 64 * 1024];
} read_win;

static const uint8_t *read_fetch(SfWal *wal, uint64_t offset, size_t len)
{
    if (read_win.owner != wal) {
        read_win.owner = wal;
        read_win.len = 0;
    }
    return scan_fetch(wal->fd, read_win.buf, sizeof read_win.buf,
                      &read_win.off, &read_win.len, wal->valid_end, offset,
                      len);
}

static void read_drop(const SfWal *wal)
{
    if (read_win.owner == wal)
        read_win.owner = NULL;
}

// The record at p passes its CRC if it ends at end instead: one of its two
// length fields was damaged. A torn append never passes (short of a CRC
// collision), even when its value holds whole records copied from a WAL.
static bool ends_at(const uint8_t *p, size_t end)
{
    Head head;
    if (!head_parse(p, &head) || end < head.header_len)
        return false;
    uint8_t h[SF_WAL_HEADER_V2];
    size_t body = end - head.header_len;
    uint32_t want = get32(p + 24);
    for (int field = 16; field <= 20; field += 4) {
        uint32_t kept = field == 16 ? head.value_len : head.key_len;
        if (body < kept ||
            body - kept > (field == 16 ? SF_WAL_KEY_MAX : SF_WAL_VALUE_MAX))
            continue;
        uint32_t key_len = field == 16 ? (uint32_t)(body - kept) : kept;
        memcpy(h, p, head.header_len);
        put32(h + field, (uint32_t)(body - kept));
        const uint8_t *key = p + head.header_len;
        if (crc_record(h, head.header_len, key, key_len, key + key_len,
                       body - key_len) == want)
            return true;
    }
    return false;
}

// The bad record at p claims len bytes. It is a damaged record, not an append
// cut short, if it ends exactly where a whole later record starts, or at EOF.
// Any seq: a copy of an older record there still marks the damaged one's end.
static bool holds_record(const uint8_t *p, size_t len)
{
    for (size_t i = 1; i + SF_WAL_HEADER <= len; i++) {
        Head head;
        if (p[i] != magic[0] || !head_parse(p + i, &head) ||
            (uint64_t)head.header_len + head.key_len + head.value_len > len - i)
            continue;
        const uint8_t *key = p + i + head.header_len;
        if (crc_record(p + i, head.header_len, key, head.key_len,
                       key + head.key_len, head.value_len) ==
                get32(p + i + 24) &&
            ends_at(p, i))
            return true;
    }
    return ends_at(p, len);
}

// An append cut short starts with the magic, up to where the zeros of an
// unwritten sector begin. Anything else is not our log.
static bool torn_start(int fd, uint64_t offset, uint64_t size)
{
    uint8_t p[sizeof magic];
    size_t n = size - offset < sizeof p ? (size_t)(size - offset) : sizeof p;
    size_t same = 0;
    if (!read_at(fd, p, n, offset))
        return false;
    while (same < n && p[same] == magic[same])
        same++;
    return same == n || all_zero(fd, offset + same, size);
}

// torn_out: the bad bytes can only be an interrupted append (they reach EOF
// or are crash zero-fill). Anything else is corruption and is never truncated.
static bool scan_fd(int fd, SfWalApply apply, void *ctx, uint64_t *records_out,
                    uint64_t *last_seq_out, uint64_t *valid_end_out,
                    bool *malformed_out, bool *torn_out)
{
    struct stat st;
    if (fstat(fd, &st) < 0 || st.st_size < 0)
        return false;
    uint64_t size = (uint64_t)st.st_size, offset = 0, records = 0;
    uint64_t last_seq = 0;
    // shortcut: static, so scans must not nest (callbacks never scan).
    static uint8_t win[SCAN_WINDOW];
    uint64_t win_off = 0;
    size_t win_len = 0;
    bool malformed = false, torn = false;
    while (offset < size) {
        if (size - offset < SF_WAL_HEADER) {
            malformed = true;
            torn = torn_start(fd, offset, size);
            break;
        }
        const uint8_t *record = scan_fetch(fd, win, sizeof win, &win_off,
                                           &win_len, size, offset,
                                           SF_WAL_HEADER);
        if (!record)
            return false;
        Head head;
        if (!head_parse(record, &head)) {
            // Zeros from inside the header on: power loss tore the header at
            // a sector edge. Like a short tail, nothing after it is lost.
            malformed = true;
            torn = torn_start(fd, offset, size) &&
                   all_zero(fd, offset + SF_WAL_HEADER, size);
            break;
        }
        uint64_t total = (uint64_t)head.header_len + head.key_len +
                         head.value_len;
        if (total > size - offset) {
            // size - offset < total <= SF_WAL_RECORD_MAX: fits the window.
            record = scan_fetch(fd, win, sizeof win, &win_off, &win_len, size,
                                offset, (size_t)(size - offset));
            if (!record)
                return false;
            malformed = true;
            torn = !holds_record(record, (size_t)(size - offset));
            break;
        }
        record = scan_fetch(fd, win, sizeof win, &win_off, &win_len, size,
                            offset, (size_t)total);
        if (!record)
            return false;
        const uint8_t *key = record + head.header_len;
        const uint8_t *value = key + head.key_len;
        uint32_t crc = crc_record(record, head.header_len, key, head.key_len,
                                  value, head.value_len);
        uint64_t seq = head.seq;
        if (crc != get32(record + 24) || seq <= last_seq) {
            // Torn only if nothing written follows: unflushed extents read
            // back as zeros after power loss. A valid record with an old seq
            // is corruption, never a torn write.
            malformed = true;
            torn = crc != get32(record + 24) &&
                   !holds_record(record, (size_t)total) &&
                   (offset + total == size || all_zero(fd, offset + total, size));
            break;
        }
        SfStamp stamp;
        sf_wal_record_stamp(record, &stamp);
        if (apply &&
            !apply(ctx, head.op, seq, record[4], &stamp, key, head.key_len,
                   value, head.value_len, offset, (uint32_t)total))
            return false;
        records++;
        last_seq = seq;
        offset += total;
    }
    *records_out = records;
    *last_seq_out = last_seq;
    *valid_end_out = offset;
    *malformed_out = malformed;
    if (torn_out)
        *torn_out = torn;
    return true;
}

// POSIX locks are per process and drop when *any* fd of the file closes, so
// files held in this process are tracked here and refused before open().
enum { SF_WAL_HELD_MAX = 16 };
static struct {
    dev_t dev;
    ino_t ino;
} held[SF_WAL_HELD_MAX];
static unsigned held_count;

static int held_find(dev_t dev, ino_t ino)
{
    for (unsigned i = 0; i < held_count; i++)
        if (held[i].dev == dev && held[i].ino == ino)
            return (int)i;
    return -1;
}

bool sf_wal_open(SfWal *wal, const char *path, bool create, bool repair_tail)
{
    if (!wal || !path)
        return false;
    memset(wal, 0, sizeof *wal);
    read_drop(wal);
    wal->fd = -1;
    wal->fail_sync = wal->fail_append = wal->fail_replace_sync = -1;
    wal->next_seq = 1;
    struct stat st;
    if (held_count == SF_WAL_HELD_MAX ||
        (stat(path, &st) == 0 && held_find(st.st_dev, st.st_ino) >= 0))
        return false;
    bool created = false;
    int fd = create ? open(path, O_RDWR | O_CREAT | O_EXCL, 0600) : -1;
    if (fd >= 0)
        created = true;
    else if (!create || errno == EEXIST)
        fd = open(path, O_RDWR);
    // A new file's directory entry must be durable before its first records.
    if (fd < 0 || (created && !sf_wal_sync_dir(path))) {
        if (fd >= 0)
            close(fd);
        return false;
    }
    struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
    if (fstat(fd, &st) < 0 || held_find(st.st_dev, st.st_ino) >= 0 ||
        fcntl(fd, F_SETLK, &lock) < 0) {
        close(fd);
        return false;
    }
    uint64_t records, last_seq, valid_end;
    bool malformed, torn;
    if (!scan_fd(fd, NULL, NULL, &records, &last_seq, &valid_end, &malformed,
                 &torn)) {
        close(fd);
        return false;
    }
    (void)records;
    if (malformed) {
        if (!repair_tail || !torn || ftruncate(fd, (off_t)valid_end) < 0) {
            close(fd);
            return false;
        }
    }
    if (last_seq == UINT64_MAX || lseek(fd, (off_t)valid_end, SEEK_SET) < 0) {
        close(fd);
        return false;
    }
    wal->fd = fd;
    wal->next_seq = last_seq + 1;
    wal->valid_end = valid_end;
    wal->synced_end = valid_end;
    held[held_count].dev = st.st_dev;
    held[held_count].ino = st.st_ino;
    held_count++;
    return true;
}

bool sf_wal_append(SfWal *wal, unsigned op, const void *key, size_t key_len,
                   const void *value, size_t value_len, uint64_t *seq_out)
{
    return sf_wal_append_stamped(wal, NULL, op, key, key_len, value, value_len,
                                 seq_out);
}

bool sf_wal_append_stamped(SfWal *wal, const SfStamp *stamp, unsigned op,
                           const void *key, size_t key_len, const void *value,
                           size_t value_len, uint64_t *seq_out)
{
    return sf_wal_append_version(wal, stamp ? 2 : 1, stamp, op, key, key_len,
                                 value, value_len, seq_out);
}

bool sf_wal_append_version(SfWal *wal, unsigned version, const SfStamp *stamp,
                           unsigned op, const void *key, size_t key_len,
                           const void *value, size_t value_len,
                           uint64_t *seq_out)
{
    if (!wal || wal->fd < 0 || (key_len && !key) || (value_len && !value) ||
        !wal->next_seq || wal->next_seq == UINT64_MAX ||
        (version != 1 && version != 2 && version != 3) ||
        (version == 1) != !stamp)
        return false;
    if (wal->fail_append == 0)
        return false;
    if (wal->fail_append > 0)
        wal->fail_append--;
    uint64_t seq = wal->next_seq;
    uint8_t header[SF_WAL_HEADER_V2];
    memcpy(header, magic, sizeof magic);
    header[4] = (uint8_t)version;
    header[5] = (uint8_t)op;
    put16(header + 6, 0);
    put64(header + 8, seq);
    put32(header + 16, (uint32_t)key_len);
    put32(header + 20, (uint32_t)value_len);
    if (key_len > SF_WAL_KEY_MAX || value_len > SF_WAL_VALUE_MAX)
        return false;
    Head head;
    if (!head_parse(header, &head))
        return false;
    if (version != 1 && stamp) {
        put32(header + 28, stamp->origin);
        put64(header + 32, stamp->oseq);
        put64(header + 40, stamp->lamport);
    }
    put32(header + 24, crc_record(header, head.header_len, key, key_len,
                                  value, value_len));
    uint64_t total = (uint64_t)head.header_len + key_len + value_len;
    struct iovec iov[3] = {{header, head.header_len},
                           {(void *)key, key_len},
                           {(void *)value, value_len}};
    int count = 1 + (key_len > 0);
    if (value_len)
        iov[count++] = iov[2];
    // The file offset is valid_end: open, truncate and the failure path
    // below seek there, and reads use pread (an lseek per append cost a
    // fifth of a merging receiver's syscall time).
    if (!write_iov(wal->fd, iov, count)) {
        // ENOSPC/EIO mid-record: drop the partial bytes, or a later shorter
        // record would leave garbage that the next open calls corruption.
        // If even that fails, refuse every later append (fail closed).
        if (ftruncate(wal->fd, (off_t)wal->valid_end) < 0 ||
            lseek(wal->fd, (off_t)wal->valid_end, SEEK_SET) < 0)
            wal->next_seq = UINT64_MAX;
        return false;
    }
    wal->valid_end += total;
    wal->next_seq++;
    if (seq_out)
        *seq_out = seq;
    return true;
}

bool sf_wal_scan(SfWal *wal, SfWalApply apply, void *ctx)
{
    if (!wal || wal->fd < 0)
        return false;
    uint64_t records, last_seq, valid_end;
    bool malformed;
    if (!scan_fd(wal->fd, apply, ctx, &records, &last_seq, &valid_end,
                 &malformed, NULL))
        return false;
    return !malformed;
}

bool sf_wal_parse_record(const uint8_t *record, size_t len, unsigned *op_out,
                         uint64_t *seq_out, const uint8_t **key_out,
                         size_t *key_len_out, const uint8_t **value_out,
                         size_t *value_len_out)
{
    Head head;
    if (!record || len < SF_WAL_HEADER || len > SF_WAL_RECORD_MAX ||
        !head_parse(record, &head) ||
        (uint64_t)head.header_len + head.key_len + head.value_len != len)
        return false;
    unsigned op = head.op;
    uint32_t key_len = head.key_len, value_len = head.value_len;
    uint64_t seq = head.seq;
    const uint8_t *key = record + head.header_len;
    const uint8_t *value = key + key_len;
    if (crc_record(record, head.header_len, key, key_len, value, value_len) !=
        get32(record + 24))
        return false;
    if (op_out)
        *op_out = op;
    if (seq_out)
        *seq_out = seq;
    if (key_out)
        *key_out = key;
    if (key_len_out)
        *key_len_out = key_len;
    if (value_out)
        *value_out = value;
    if (value_len_out)
        *value_len_out = value_len;
    return true;
}

// Records are seq-ordered, so a lookup at or after the cursor resumes there:
// sequential reads (sync send, resend, duplicate checks) cost O(1) each.
static bool find_record(SfWal *wal, uint64_t seq, uint64_t *offset_out,
                        uint64_t *total_out)
{
    // One cursor per reader position: sync links read at different seqs, and
    // a single shared cursor made each of them rescan the log from the start.
    uint64_t size = wal->valid_end, offset = 0;
    unsigned slot = SF_WAL_CURSORS;
    for (unsigned i = 0; i < SF_WAL_CURSORS; i++)
        if (wal->read_seq[i] && wal->read_seq[i] <= seq &&
            wal->read_off[i] < size &&
            (slot == SF_WAL_CURSORS || wal->read_seq[i] > wal->read_seq[slot]))
            slot = i;
    if (slot < SF_WAL_CURSORS) {
        offset = wal->read_off[slot];
    } else {
        slot = wal->read_next;
        wal->read_next = (slot + 1) % SF_WAL_CURSORS;
    }
    while (offset < size) {
        if (size - offset < SF_WAL_HEADER)
            return false;
        const uint8_t *header = read_fetch(wal, offset, SF_WAL_HEADER);
        Head head;
        if (!header || !head_parse(header, &head))
            return false;
        uint64_t current = head.seq;
        uint64_t total = (uint64_t)head.header_len + head.key_len +
                         head.value_len;
        if (total > size - offset || current > seq)
            return false;
        if (current == seq) {
            wal->read_seq[slot] = seq;
            wal->read_off[slot] = offset;
            *offset_out = offset;
            *total_out = total;
            return true;
        }
        offset += total;
    }
    return false;
}

bool sf_wal_read(SfWal *wal, uint64_t seq, uint8_t *record, size_t capacity,
                 size_t *record_len)
{
    if (!wal || wal->fd < 0 || !seq || !record || !record_len)
        return false;
    uint64_t offset = 0, total = 0;
    const uint8_t *bytes = NULL;
    if (!find_record(wal, seq, &offset, &total) || total > capacity ||
        !(bytes = read_fetch(wal, offset, (size_t)total)))
        return false;
    memcpy(record, bytes, (size_t)total);
    if (!sf_wal_parse_record(record, (size_t)total, NULL, NULL, NULL, NULL,
                             NULL, NULL))
        return false;
    *record_len = (size_t)total;
    return true;
}

bool sf_wal_truncate(SfWal *wal, uint64_t seq)
{
    uint64_t offset = 0, total = 0;
    if (!wal || wal->fd < 0 || !seq || !find_record(wal, seq, &offset, &total) ||
        ftruncate(wal->fd, (off_t)offset) < 0 ||
        lseek(wal->fd, (off_t)offset, SEEK_SET) < 0 ||
        !sf_wal_durable(wal->fd))
        return false;
    wal->valid_end = offset;
    wal->synced_end = offset;
    wal->next_seq = seq;
    memset(wal->read_seq, 0, sizeof wal->read_seq);
    read_drop(wal);
    return true;
}

bool sf_wal_sync_dir(const char *path)
{
    char dir[4096];
    const char *slash = strrchr(path, '/');
#ifdef _WIN32
    const char *back = strrchr(path, '\\');
    if (back && (!slash || back > slash))
        slash = back;
#endif
    size_t len = slash ? (size_t)(slash - path) : 0;
    if (len >= sizeof dir)
        return false;
    if (!slash)
        strcpy(dir, ".");
    else if (!len)
        strcpy(dir, "/");
    else {
        memcpy(dir, path, len);
        dir[len] = 0;
    }
#ifdef _WIN32
    // NTFS logs directory changes in its journal, which FlushFileBuffers on
    // a file of the volume writes out, and renames are write-through
    // (os_rename). A directory cannot be flushed without write access to it,
    // so only check that it exists.
    struct stat st;
    return stat(dir, &st) == 0 && S_ISDIR(st.st_mode);
#else
    int fd = open(dir, O_RDONLY);
    if (fd < 0)
        return false;
    // Some systems cannot fsync a directory (EINVAL/EBADF); their metadata
    // is then as durable as it gets, as PostgreSQL also assumes.
    bool ok = sf_wal_durable(fd) || errno == EINVAL || errno == EBADF;
    close(fd);
    return ok;
#endif
}

bool sf_wal_durable(int fd)
{
#ifdef F_FULLFSYNC
    // Darwin's fsync stops at the drive's volatile cache; F_FULLFSYNC flushes
    // it (Apple fsync(2)). Some filesystems refuse it: fall back to fsync.
    if (fcntl(fd, F_FULLFSYNC) == 0)
        return true;
#endif
    return fsync(fd) == 0;
}

// Records go out through one buffer: a write per record made compaction of
// a log of small records syscall-bound.
static uint8_t compact_buf[256 * 1024];

static bool compact_put(int fd, size_t *used, const uint8_t *bytes, size_t len)
{
    struct iovec iov = {compact_buf, *used};
    if (*used + len > sizeof compact_buf) {
        if (*used && !write_iov(fd, &iov, 1))
            return false;
        *used = 0;
    }
    memcpy(compact_buf + *used, bytes, len);
    *used += len;
    return true;
}

bool sf_wal_compact_to(SfWal *wal, const char *path, SfWalKeep keep,
                       void *ctx, SfWal *out)
{
    struct stat st;
    // Never adopt (and on failure unlink) a file that was already there.
    if (!wal || wal->fd < 0 || !path || !keep || !out ||
        lstat(path, &st) == 0 || errno != ENOENT ||
        !sf_wal_open(out, path, true, false))
        return false;
    static uint8_t record[SF_WAL_RECORD_MAX];
    uint8_t noop[SF_WAL_HEADER_V2];
    size_t used = 0;
    bool ok = true;
    for (uint64_t seq = 1; ok && seq < wal->next_seq; seq++) {
        size_t len = 0, key_len, value_len;
        unsigned op;
        uint64_t got;
        const uint8_t *key, *value;
        ok = sf_wal_read(wal, seq, record, sizeof record, &len) &&
             sf_wal_parse_record(record, len, &op, &got, &key, &key_len,
                                 &value, &value_len) &&
             got == seq;
        if (!ok)
            break;
        SfStamp stamp;
        sf_wal_record_stamp(record, &stamp);
        unsigned version = record[4];
        if ((version == 2 || version == 3) &&
            (op == SF_WAL_PUT || op == SF_WAL_DELETE) &&
            !keep(ctx, version, record, len, op, &stamp, key, key_len)) {
            memcpy(noop, record, SF_WAL_HEADER_V2);
            noop[4] = (uint8_t)version;
            noop[5] = SF_WAL_NOOP;
            put32(noop + 16, 0);
            put32(noop + 20, 0);
            put32(noop + 24, crc_record(noop, SF_WAL_HEADER_V2, NULL, 0,
                                        NULL, 0));
            ok = compact_put(out->fd, &used, noop, sizeof noop);
            len = sizeof noop;
        } else {
            ok = compact_put(out->fd, &used, record, len);
        }
        out->valid_end += len;
    }
    struct iovec iov = {compact_buf, used};
    if (ok && used)
        ok = write_iov(out->fd, &iov, 1);
    out->next_seq = wal->next_seq;
    if (ok && sf_wal_sync(out))
        return true;
    sf_wal_close(out);
    unlink(path);
    return false;
}

bool sf_wal_replace(SfWal *wal, SfWal *out, const char *tmp, const char *path)
{
    if (!wal || !out || wal->fd < 0 || out->fd < 0 || !tmp || !path)
        return false;
    int fail_replace_sync = wal->fail_replace_sync;
#ifdef _WIN32
    // Windows cannot rename over a file that is still open: close the old
    // log first and, if the rename fails, open it again.
    sf_wal_close(wal);
    if (rename(tmp, path) < 0) {
        (void)sf_wal_open(wal, path, false, false);
        return false;
    }
#else
    if (rename(tmp, path) < 0)
        return false;
    // path now names the copy: appends must go there from here on.
    sf_wal_close(wal);
#endif
    read_drop(out);
    *wal = *out;
    out->fd = -1;
    wal->fail_replace_sync = fail_replace_sync;
    if (fail_replace_sync == 0) {
        wal->fail_replace_sync = -1;
        wal->next_seq = UINT64_MAX;
        return false;
    }
    if (fail_replace_sync > 0)
        wal->fail_replace_sync = fail_replace_sync - 1;
    if (sf_wal_sync_dir(path))
        return true;
    wal->next_seq = UINT64_MAX; // the rename may not survive power loss
    return false;
}

bool sf_wal_sync(SfWal *wal)
{
    if (!wal)
        return false;
    if (wal->fail_sync == 0)
        return false;
    if (wal->fail_sync > 0)
        wal->fail_sync--;
    if (wal->fd < 0 || wal->next_seq == UINT64_MAX)
        return false;
    if (!sf_wal_durable(wal->fd)) {
        // The kernel may drop the pages it could not write and report the
        // next fsync as good (Rebello et al. 2020): never try again.
        wal->next_seq = UINT64_MAX;
        return false;
    }
    wal->synced_end = wal->valid_end;
    wal->sync_count++;
    return true;
}

bool sf_wal_close(SfWal *wal)
{
    if (!wal)
        return false;
    struct stat st;
    if (wal->fd >= 0 && fstat(wal->fd, &st) == 0) {
        int i = held_find(st.st_dev, st.st_ino);
        if (i >= 0)
            held[i] = held[--held_count];
    }
    bool ok = wal->fd < 0 || close(wal->fd) == 0;
    wal->fd = -1;
    memset(wal->read_seq, 0, sizeof wal->read_seq);
    read_drop(wal);
    wal->next_seq = 1;
    wal->valid_end = 0;
    wal->synced_end = 0;
    return ok;
}
