#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE // SO_NOSIGPIPE
#include "p9_client.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include "os.h"
#else
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

enum {
    ROOT_FID = 0, WORK_FID = 1, HELD_FIRST = 2, HELD_LIMIT = 32,
    MAX_WELEM = 16, NAME_LEN_MAX = 255
};
enum { NO_REPLY = 0 }; // a reply type no request expects
#define DMDIR UINT32_C(0x80000000)

typedef struct {
    const uint8_t *p;
    size_t len, pos;
    bool ok;
} Body;

static uint16_t le16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (uint16_t)p[1] << 8);
}

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
           (uint32_t)p[3] << 24;
}

static const uint8_t *take(Body *b, size_t n)
{
    if (!b->ok || b->len - b->pos < n) {
        b->ok = false;
        return NULL;
    }
    b->pos += n;
    return b->p + b->pos - n;
}

static uint32_t get32(Body *b)
{
    const uint8_t *p = take(b, 4);
    return p ? le32(p) : 0;
}

static uint64_t get64(Body *b)
{
    uint64_t low = get32(b);
    return low | (uint64_t)get32(b) << 32;
}

static bool get_str(Body *b, const uint8_t **text, size_t *len)
{
    const uint8_t *p = take(b, 2);
    *len = p ? le16(p) : 0;
    *text = take(b, *len);
    return b->ok;
}

static bool body_done(const Body *b)
{
    return b->ok && b->pos == b->len;
}

static void drop(SfP9Client *c)
{
    if (c->fd >= 0)
        close(c->fd);
    c->fd = -1;
    c->inflight = 0;
    c->held_mask = 0;
}

static int broken(SfP9Client *c)
{
    drop(c);
    return -EIO;
}

static bool put(SfP9Client *c, size_t *pos, const void *data, size_t len)
{
    if (len > c->msize - *pos)
        return false;
    memcpy(c->tx + *pos, data, len);
    *pos += len;
    return true;
}

static bool put8(SfP9Client *c, size_t *pos, uint8_t value)
{
    return put(c, pos, &value, 1);
}

static bool put16(SfP9Client *c, size_t *pos, uint16_t value)
{
    uint8_t b[2] = {(uint8_t)value, (uint8_t)(value >> 8)};
    return put(c, pos, b, 2);
}

static bool put32(SfP9Client *c, size_t *pos, uint32_t value)
{
    return put16(c, pos, (uint16_t)value) &&
           put16(c, pos, (uint16_t)(value >> 16));
}

static bool put64(SfP9Client *c, size_t *pos, uint64_t value)
{
    return put32(c, pos, (uint32_t)value) &&
           put32(c, pos, (uint32_t)(value >> 32));
}

static bool put_str(SfP9Client *c, size_t *pos, const char *text, size_t len)
{
    return len <= 0xffff && put16(c, pos, (uint16_t)len) &&
           put(c, pos, text, len);
}

static size_t begin(SfP9Client *c, uint8_t type)
{
    // One request in flight: any tag but NOTAG would do; vary it so a stale
    // reply to an earlier request cannot match.
    uint16_t tag = SF_P9_NOTAG;
    if (type != SF_P9_TVERSION) {
        tag = c->tag;
        c->tag = (uint16_t)((c->tag + 1) % SF_P9_NOTAG);
    }
    c->tx[4] = type;
    c->tx[5] = (uint8_t)tag;
    c->tx[6] = (uint8_t)(tag >> 8);
    return 7;
}

static int64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static bool wait_fd(int fd, short events, int64_t deadline)
{
    for (;;) {
        int64_t left = deadline - now_ms();
        if (left <= 0)
            return false;
        struct pollfd p = {fd, events, 0};
        int n = poll(&p, 1, left > INT_MAX ? INT_MAX : (int)left);
        if (n < 0 && errno == EINTR)
            continue;
        return n > 0; // POLLHUP/POLLERR: the next send/recv reports it
    }
}

static bool send_all(SfP9Client *c, const uint8_t *p, size_t len,
                     int64_t deadline)
{
    int flags = 0;
#ifdef MSG_NOSIGNAL
    flags = MSG_NOSIGNAL;
#endif
    while (len) {
        ssize_t n = send(c->fd, p, len, flags);
        if (n > 0) {
            p += n;
            len -= (size_t)n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) &&
                   wait_fd(c->fd, POLLOUT, deadline)) {
            continue;
        } else {
            return false;
        }
    }
    return true;
}

static bool recv_all(SfP9Client *c, uint8_t *p, size_t len, int64_t deadline)
{
    while (len) {
        ssize_t n = recv(c->fd, p, len, 0);
        if (n > 0) {
            p += n;
            len -= (size_t)n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) &&
                   wait_fd(c->fd, POLLIN, deadline)) {
            continue;
        } else {
            return false; // EOF, error or timeout
        }
    }
    return true;
}

// Rerror strings semfsd sends that name a cause (as in the Linux v9fs
// table); anything else is EIO.
static int error_code(const uint8_t *text, size_t len)
{
    static const struct {
        const char *text;
        int code;
    } map[] = {{"file does not exist", ENOENT},
               {"not found", ENOENT},
               {"file exists", EEXIST},
               {"Is a directory", EISDIR},
               {"Not a directory", ENOTDIR},
               {"Directory not empty", ENOTEMPTY},
               {"Invalid cross-device link", EXDEV},
               {"Invalid argument", EINVAL},
#ifdef ESTALE
               {"Stale file handle", ESTALE}
#else
               {"Stale file handle", EIO}
#endif
    };
    for (size_t i = 0; i < sizeof map / sizeof map[0]; i++)
        if (strlen(map[i].text) == len && !memcmp(map[i].text, text, len))
            return -map[i].code;
    return -EIO;
}

// Sends tx[0..len) without waiting for its reply, which reply() reads.
// version(5) lets a client have several requests outstanding; semfsd, like
// any single-threaded server, answers them in the order sent.
static int send_req(SfP9Client *c, size_t len)
{
    if (c->fd < 0)
        return -ENOTCONN;
    if (c->inflight == (int)(sizeof c->sent / sizeof c->sent[0]))
        return broken(c);
    c->tx[0] = (uint8_t)len;
    c->tx[1] = (uint8_t)(len >> 8);
    c->tx[2] = (uint8_t)(len >> 16);
    c->tx[3] = (uint8_t)(len >> 24);
    c->sent[c->inflight++] = le16(c->tx + 5);
    if (!send_all(c, c->tx, len, now_ms() + c->timeout_ms))
        return broken(c);
    return 0;
}

// Reads the reply to the oldest request sent into rx. 0: a reply of type
// want, body at rx + 7. Rerror: its errno, connection kept. Anything else
// drops the connection: after a lost or malformed reply the session state
// is unknown.
static int reply(SfP9Client *c, uint8_t want, Body *body)
{
    if (c->fd < 0)
        return -ENOTCONN;
    if (!c->inflight)
        return broken(c);
    uint16_t tag = c->sent[0];
    c->inflight--;
    memmove(c->sent, c->sent + 1, (size_t)c->inflight * sizeof tag);
    int64_t deadline = now_ms() + c->timeout_ms;
    if (!recv_all(c, c->rx, 4, deadline))
        return broken(c);
    uint32_t size = le32(c->rx);
    if (size < 7 || size > c->msize ||
        !recv_all(c, c->rx + 4, size - 4, deadline) ||
        le16(c->rx + 5) != tag)
        return broken(c);
    Body b = {c->rx + 7, size - 7, 0, true};
    *body = b;
    if (c->rx[4] == want)
        return 0;
    const uint8_t *text = NULL;
    size_t text_len = 0;
    if (c->rx[4] != SF_P9_RERROR || !get_str(body, &text, &text_len) ||
        !body_done(body))
        return broken(c);
    return error_code(text, text_len);
}

static int rpc(SfP9Client *c, size_t len, uint8_t want, Body *body)
{
    int rc = send_req(c, len);
    return rc ? rc : reply(c, want, body);
}

// Replies with no body (Rclunk, Rremove, Rwstat).
static int reply_empty(SfP9Client *c, uint8_t want)
{
    Body b;
    int rc = reply(c, want, &b);
    return rc || body_done(&b) ? rc : broken(c);
}

static int rpc_empty(SfP9Client *c, size_t len, uint8_t want)
{
    int rc = send_req(c, len);
    return rc ? rc : reply_empty(c, want);
}

static int handshake(SfP9Client *c)
{
    c->msize = SF_P9_MAX_MSG;
    size_t pos = begin(c, SF_P9_TVERSION);
    Body b;
    const uint8_t *version = NULL;
    size_t version_len = 0;
    if (!put32(c, &pos, SF_P9_MAX_MSG) || !put_str(c, &pos, "9P2000", 6) ||
        rpc(c, pos, SF_P9_RVERSION, &b))
        return broken(c);
    uint32_t msize = get32(&b);
    if (!get_str(&b, &version, &version_len) || !body_done(&b) ||
        msize < 256 || msize > SF_P9_MAX_MSG || version_len != 6 ||
        memcmp(version, "9P2000", 6))
        return broken(c);
    c->msize = msize;
    pos = begin(c, SF_P9_TATTACH);
    if (!put32(c, &pos, ROOT_FID) || !put32(c, &pos, SF_P9_NOFID) ||
        !put_str(c, &pos, "", 0) || !put_str(c, &pos, "", 0) ||
        rpc(c, pos, SF_P9_RATTACH, &b))
        return broken(c);
    const uint8_t *qid = take(&b, 13);
    if (!body_done(&b) || !(qid[0] & 0x80))
        return broken(c);
    c->generation = (c->generation + 1) & 0xffffffu;
    if (!c->generation)
        c->generation = 1;
    return 0;
}

void sf_p9c_init(SfP9Client *c, const char *socket_path, int timeout_ms)
{
    c->fd = -1;
    c->path = socket_path;
    c->timeout_ms = timeout_ms > 0 ? timeout_ms : 1;
    c->msize = SF_P9_MAX_MSG;
    c->tag = 0;
    c->inflight = 0;
    c->generation = 0;
    c->held_mask = 0;
}

int sf_p9c_adopt(SfP9Client *c, int fd)
{
    drop(c);
    int flags = fcntl(fd, F_GETFL);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0 ||
        fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) {
        close(fd);
        return -EIO;
    }
#ifdef SO_NOSIGPIPE
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
    c->fd = fd;
    return handshake(c);
}

int sf_p9c_connect(SfP9Client *c)
{
    drop(c);
    struct sockaddr_un address;
    size_t len = c->path ? strlen(c->path) : 0;
    if (!len || len >= sizeof address.sun_path)
        return -EINVAL;
    memset(&address, 0, sizeof address);
    address.sun_family = AF_UNIX;
    memcpy(address.sun_path, c->path, len + 1);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return -errno;
    // Nonblocking from the start: a full listen backlog must not block us.
    int flags = fcntl(fd, F_GETFL);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        close(fd);
        return -EIO;
    }
    if (connect(fd, (const struct sockaddr *)&address, sizeof address) < 0) {
        int error = errno;
        socklen_t error_len = sizeof error;
        if (error != EINPROGRESS ||
            !wait_fd(fd, POLLOUT, now_ms() + c->timeout_ms) ||
            getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &error_len) < 0 ||
            error) {
            close(fd);
            return error == EINPROGRESS ? -ETIMEDOUT : -error;
        }
    }
    return sf_p9c_adopt(c, fd);
}

void sf_p9c_close(SfP9Client *c)
{
    drop(c);
}

static int ready(SfP9Client *c)
{
    if (c->fd >= 0)
        return 0;
    return c->path && !sf_p9c_connect(c) ? 0 : -ENOTCONN;
}

// FUSE hands over normalized absolute paths; anything else is refused before
// it reaches the server.
static int check_path(const char *path);

static uint32_t held_fid(uint32_t handle)
{
    return handle & 0xffu;
}

static bool held_valid(const SfP9Client *c, uint32_t handle)
{
    uint32_t fid = held_fid(handle);
    return c->generation && (handle >> 8) == c->generation &&
           fid >= HELD_FIRST && fid < HELD_LIMIT &&
           (c->held_mask & (UINT64_C(1) << fid));
}

static int held_alloc(SfP9Client *c, uint32_t *fid)
{
    for (uint32_t i = HELD_FIRST; i < HELD_LIMIT; i++)
        if (!(c->held_mask & (UINT64_C(1) << i))) {
            c->held_mask |= UINT64_C(1) << i;
            *fid = i;
            return 0;
        }
    return -EMFILE;
}

static int clunk_fid(SfP9Client *c, uint32_t fid)
{
    size_t pos = begin(c, SF_P9_TCLUNK);
    if (!put32(c, &pos, fid))
        return broken(c);
    int rc = rpc_empty(c, pos, SF_P9_RCLUNK);
    if (rc && c->fd >= 0)
        rc = broken(c);
    return rc;
}

// Walks path onto a separate fid (one round trip per 16 names).
static int walk_fid(SfP9Client *c, const char *path, uint32_t fid,
                    bool *is_dir)
{
    const char *s = path + 1;
    uint32_t from = ROOT_FID;
    *is_dir = true;
    bool exists = false;
    do {
        size_t pos = begin(c, SF_P9_TWALK);
        (void)(put32(c, &pos, from) && put32(c, &pos, fid));
        size_t count_at = pos;
        bool fits = put16(c, &pos, 0);
        uint16_t count = 0;
        while (fits && *s && count < MAX_WELEM) {
            const char *slash = strchr(s, '/');
            size_t n = slash ? (size_t)(slash - s) : strlen(s);
            fits = put_str(c, &pos, s, n);
            s += slash ? n + 1 : n;
            count++;
        }
        if (!fits) {
            if (exists)
                (void)clunk_fid(c, fid);
            return -ENAMETOOLONG;
        }
        c->tx[count_at] = (uint8_t)count;
        c->tx[count_at + 1] = (uint8_t)(count >> 8);
        Body b;
        int rc = rpc(c, pos, SF_P9_RWALK, &b);
        if (rc) {
            if (exists)
                (void)clunk_fid(c, fid);
            return rc;
        }
        const uint8_t *p = take(&b, 2);
        uint16_t walked = p ? le16(p) : 0;
        const uint8_t *qids = take(&b, (size_t)walked * 13);
        if (!body_done(&b) || walked > count)
            return broken(c);
        if (walked < count) {
            if (exists || from == fid)
                (void)clunk_fid(c, fid);
            return -ENOENT;
        }
        if (count)
            *is_dir = qids[(size_t)(count - 1) * 13] & 0x80;
        exists = true;
        from = fid;
    } while (*s);
    return 0;
}

int sf_p9c_open_handle(SfP9Client *c, const char *path, int flags,
                       uint32_t *handle)
{
    if (!handle)
        return -EINVAL;
    int rc = check_path(path);
    if (rc)
        return rc;
    rc = ready(c);
    if (rc)
        return rc;
    bool is_dir = false;
    uint32_t fid = 0;
    if ((rc = held_alloc(c, &fid)))
        return rc;
    if ((rc = walk_fid(c, path, fid, &is_dir))) {
        c->held_mask &= ~(UINT64_C(1) << fid);
        return rc;
    }
    int access = flags & O_ACCMODE;
    bool trunc = (flags & O_TRUNC) && access != O_RDONLY;
    uint8_t mode = (uint8_t)((access == O_WRONLY ? 1 : access == O_RDWR ? 2 : 0) |
                             (trunc ? SF_P9_OTRUNC : 0));
    size_t pos = begin(c, SF_P9_TOPEN);
    if (!put32(c, &pos, fid) || !put8(c, &pos, mode)) {
        c->held_mask &= ~(UINT64_C(1) << fid);
        return broken(c);
    }
    Body b;
    rc = rpc(c, pos, SF_P9_ROPEN, &b);
    if (!rc) {
        (void)take(&b, 17); // qid, iounit
        if (!body_done(&b))
            rc = broken(c);
    }
    if (is_dir && access != O_RDONLY)
        rc = rc ? rc : -EISDIR;
    if (rc) {
        if (c->fd >= 0)
            (void)clunk_fid(c, fid);
        c->held_mask &= ~(UINT64_C(1) << fid);
        return rc;
    }
    *handle = (c->generation << 8) | fid;
    return 0;
}

int sf_p9c_read_handle(SfP9Client *c, uint32_t handle, uint64_t offset,
                       void *buf, size_t len, size_t *got)
{
    if (got)
        *got = 0;
    if (!held_valid(c, handle))
        return -EBADF;
    if (c->fd < 0)
        return -ENOTCONN;
    uint32_t fid = held_fid(handle);
    size_t max = c->msize - 11;
    size_t done = 0;
    while (done < len) {
        uint32_t chunk = (uint32_t)(len - done < max ? len - done : max);
        size_t pos = begin(c, SF_P9_TREAD);
        if (!put32(c, &pos, fid) || !put64(c, &pos, offset + done) ||
            !put32(c, &pos, chunk))
            return broken(c);
        Body b;
        int rc = rpc(c, pos, SF_P9_RREAD, &b);
        if (rc)
            return rc;
        uint32_t n = get32(&b);
        const uint8_t *data = take(&b, n);
        if (!body_done(&b) || n > chunk)
            return broken(c);
        if (n) {
            memcpy((uint8_t *)buf + done, data, n);
            done += n;
        }
        if (n < chunk)
            break;
    }
    if (got)
        *got = done;
    return 0;
}

int sf_p9c_write_handle(SfP9Client *c, uint32_t handle, uint64_t offset,
                        const void *buf, size_t len)
{
    if (!held_valid(c, handle))
        return -EBADF;
    if (c->fd < 0)
        return -ENOTCONN;
    uint32_t fid = held_fid(handle);
    size_t max = c->msize - 23;
    size_t done = 0;
    while (done < len) {
        size_t chunk = len - done < max ? len - done : max;
        size_t pos = begin(c, SF_P9_TWRITE);
        if (!put32(c, &pos, fid) || !put64(c, &pos, offset + done) ||
            !put32(c, &pos, (uint32_t)chunk) ||
            !put(c, &pos, (const uint8_t *)buf + done, chunk))
            return done ? (int)done : broken(c);
        Body b;
        int rc = rpc(c, pos, SF_P9_RWRITE, &b);
        if (rc)
            return done ? (int)done : rc;
        uint32_t n = get32(&b);
        if (!body_done(&b) || n > chunk) {
            int failed = broken(c);
            return done ? (int)done : failed;
        }
        if (!n)
            return done ? (int)done : -EIO;
        done += n;
    }
    return (int)done;
}

static int send_wstat_fid(SfP9Client *c, uint32_t fid, const char *name,
                          size_t name_len, uint64_t length)
{
    size_t pos = begin(c, SF_P9_TWSTAT);
    uint16_t stat_len = (uint16_t)(2 + 4 + 13 + 4 + 4 + 4 + 8 + 8 + name_len);
    bool ok = put32(c, &pos, fid) && put16(c, &pos, stat_len + 2) &&
              put16(c, &pos, stat_len) && put16(c, &pos, 0xffff) &&
              put32(c, &pos, UINT32_MAX) && put8(c, &pos, 0xff) &&
              put32(c, &pos, UINT32_MAX) && put64(c, &pos, UINT64_MAX) &&
              put32(c, &pos, UINT32_MAX) && put32(c, &pos, UINT32_MAX) &&
              put32(c, &pos, UINT32_MAX) && put64(c, &pos, length) &&
              put_str(c, &pos, name, name_len) && put_str(c, &pos, "", 0) &&
              put_str(c, &pos, "", 0) && put_str(c, &pos, "", 0);
    return ok ? send_req(c, pos) : broken(c);
}

static int wstat_fid_end(SfP9Client *c)
{
    Body b;
    int rc = reply(c, SF_P9_RWSTAT, &b);
    if (!rc)
        rc = body_done(&b) ? 0 : broken(c);
    return rc;
}

int sf_p9c_truncate_handle(SfP9Client *c, uint32_t handle, uint64_t size)
{
    if (!held_valid(c, handle))
        return -EBADF;
    if (size == UINT64_MAX)
        return -EFBIG;
    int rc = send_wstat_fid(c, held_fid(handle), "", 0, size);
    return rc ? rc : wstat_fid_end(c);
}

int sf_p9c_sync_handle(SfP9Client *c, uint32_t handle)
{
    if (!held_valid(c, handle))
        return -EBADF;
    int rc = send_wstat_fid(c, held_fid(handle), "", 0, UINT64_MAX);
    return rc ? rc : wstat_fid_end(c);
}

int sf_p9c_clunk_handle(SfP9Client *c, uint32_t handle)
{
    if (!held_valid(c, handle))
        return -EBADF;
    uint32_t fid = held_fid(handle);
    int rc = clunk_fid(c, fid);
    if (c->fd >= 0)
        c->held_mask &= ~(UINT64_C(1) << fid);
    return rc;
}

static int check_path(const char *path)
{
    if (!path || path[0] != '/')
        return -EINVAL;
    size_t len = strlen(path);
    if (len >= SF_P9_PATH_MAX)
        return -ENAMETOOLONG;
    if (len == 1)
        return 0;
    for (const char *s = path + 1;;) {
        const char *slash = strchr(s, '/');
        size_t n = slash ? (size_t)(slash - s) : strlen(s);
        if (!n || (n == 1 && s[0] == '.') ||
            (n == 2 && s[0] == '.' && s[1] == '.'))
            return -EINVAL;
        if (n > NAME_LEN_MAX)
            return -ENAMETOOLONG;
        if (!slash)
            return 0;
        s = slash + 1;
    }
}

// The send_* calls queue one request on WORK_FID. One that cannot be built
// drops the connection, as requests sent before it await replies.
static int send_clunk(SfP9Client *c)
{
    size_t pos = begin(c, SF_P9_TCLUNK);
    return put32(c, &pos, WORK_FID) ? send_req(c, pos) : broken(c);
}

// Reads the Rclunk of send_clunk; rc is the call's result so far.
static int clunk_end(SfP9Client *c, int rc)
{
    if (c->fd < 0)
        return rc ? rc : -EIO;
    int done = reply_empty(c, SF_P9_RCLUNK);
    if (done && c->fd >= 0)
        done = broken(c); // a refused clunk leaves the fid table unknown
    return rc ? rc : done;
}

static int clunk(SfP9Client *c, int rc)
{
    if (c->fd < 0)
        return rc ? rc : -EIO;
    int sent = send_clunk(c);
    return sent ? (rc ? rc : sent) : clunk_end(c, rc);
}

// Points WORK_FID at path; live only on success. *path is checked already.
static int walk(SfP9Client *c, const char *path, bool *is_dir)
{
    int rc = ready(c);
    if (rc)
        return rc;
    const char *s = path + 1;
    uint32_t from = ROOT_FID;
    *is_dir = true;
    do {
        size_t pos = begin(c, SF_P9_TWALK);
        (void)(put32(c, &pos, from) && put32(c, &pos, WORK_FID));
        size_t count_at = pos;
        bool fits = put16(c, &pos, 0);
        uint16_t count = 0;
        while (fits && *s && count < MAX_WELEM) {
            const char *slash = strchr(s, '/');
            size_t n = slash ? (size_t)(slash - s) : strlen(s);
            fits = put_str(c, &pos, s, n);
            s += slash ? n + 1 : n;
            count++;
        }
        if (!fits)
            return from == WORK_FID ? clunk(c, -ENAMETOOLONG) : -ENAMETOOLONG;
        c->tx[count_at] = (uint8_t)count;
        c->tx[count_at + 1] = (uint8_t)(count >> 8);
        Body b;
        rc = rpc(c, pos, SF_P9_RWALK, &b);
        if (rc)
            return from == WORK_FID ? clunk(c, rc) : rc;
        const uint8_t *p = take(&b, 2);
        uint16_t walked = p ? le16(p) : 0;
        const uint8_t *qids = take(&b, (size_t)walked * 13);
        if (!body_done(&b) || walked > count)
            return broken(c);
        // walk(5): a short walk leaves newfid as it was (absent or in place).
        if (walked < count)
            return from == WORK_FID ? clunk(c, -ENOENT) : -ENOENT;
        if (count)
            *is_dir = qids[(size_t)(count - 1) * 13] & 0x80;
        from = WORK_FID;
    } while (*s);
    return 0;
}

typedef struct {
    uint16_t count; // names in the Twalk in flight
    bool sent; // a Twalk is in flight: walk_end reads its reply
    bool is_dir;
} Walk;

// Starts pointing WORK_FID at path, checked already. Up to MAX_WELEM names
// go in one Twalk whose reply walk_end reads, so requests on WORK_FID can
// follow it before it is answered; a longer path is walked here.
static int walk_begin(SfP9Client *c, const char *path, Walk *w)
{
    w->sent = false;
    w->count = 0;
    w->is_dir = true;
    uint16_t names = 0;
    for (const char *s = path + 1; *s; s++)
        if (s == path + 1 || *s == '/')
            names++;
    if (names > MAX_WELEM)
        return walk(c, path, &w->is_dir);
    int rc = ready(c);
    if (rc)
        return rc;
    size_t pos = begin(c, SF_P9_TWALK);
    bool fits = put32(c, &pos, ROOT_FID) && put32(c, &pos, WORK_FID) &&
                put16(c, &pos, names);
    for (const char *s = path + 1; fits && *s;) {
        const char *slash = strchr(s, '/');
        size_t n = slash ? (size_t)(slash - s) : strlen(s);
        fits = put_str(c, &pos, s, n);
        s += slash ? n + 1 : n;
    }
    if (!fits)
        return -ENAMETOOLONG;
    if ((rc = send_req(c, pos)))
        return rc;
    w->sent = true;
    w->count = names;
    return 0;
}

// 0: WORK_FID names the path. Otherwise WORK_FID was never made, so each of
// the after requests sent behind the Twalk failed: their Rerrors are read
// and dropped, and any other reply drops the connection.
static int walk_end(SfP9Client *c, Walk *w, int after)
{
    if (!w->sent)
        return 0;
    w->sent = false;
    Body b;
    int rc = reply(c, SF_P9_RWALK, &b);
    if (!rc) {
        const uint8_t *p = take(&b, 2);
        uint16_t walked = p ? le16(p) : 0;
        const uint8_t *qids = take(&b, (size_t)walked * 13);
        if (!body_done(&b) || walked > w->count)
            return broken(c);
        if (walked == w->count) {
            if (walked)
                w->is_dir = qids[(size_t)(walked - 1) * 13] & 0x80;
            return 0;
        }
        rc = -ENOENT; // walk(5): a short walk makes no newfid
    }
    while (after-- > 0 && c->fd >= 0)
        (void)reply(c, NO_REPLY, &b);
    return rc;
}

static int send_open(SfP9Client *c, uint8_t mode)
{
    size_t pos = begin(c, SF_P9_TOPEN);
    return put32(c, &pos, WORK_FID) && put8(c, &pos, mode) ? send_req(c, pos)
                                                           : broken(c);
}

static int open_end(SfP9Client *c)
{
    Body b;
    int rc = reply(c, SF_P9_ROPEN, &b);
    if (rc)
        return rc;
    (void)take(&b, 17); // qid, iounit
    return body_done(&b) ? 0 : broken(c);
}

static int send_read(SfP9Client *c, uint64_t offset, uint32_t count)
{
    size_t pos = begin(c, SF_P9_TREAD);
    return put32(c, &pos, WORK_FID) && put64(c, &pos, offset) &&
                   put32(c, &pos, count)
               ? send_req(c, pos)
               : broken(c);
}

static int read_end(SfP9Client *c, uint32_t count, const uint8_t **data,
                    uint32_t *got)
{
    Body b;
    int rc = reply(c, SF_P9_RREAD, &b);
    if (rc)
        return rc;
    *got = get32(&b);
    *data = take(&b, *got);
    return body_done(&b) && *got <= count ? 0 : broken(c);
}

// The first error of a call's replies, read in order, wins; a dropped
// connection makes every later one -ENOTCONN, which never replaces it.
static int first(int rc, int next)
{
    return rc ? rc : next;
}

// Parses one stat(5) entry and moves past it.
static bool get_stat(Body *b, const uint8_t **name, size_t *name_len,
                     bool *is_dir, uint64_t *length)
{
    const uint8_t *p = take(b, 2);
    if (!p)
        return false;
    Body s = {b->p + b->pos, le16(p), 0, true};
    if (!take(b, s.len))
        return false;
    const uint8_t *skip = NULL;
    size_t skip_len = 0;
    (void)take(&s, 2 + 4 + 13); // type, dev, qid
    uint32_t mode = get32(&s);
    (void)take(&s, 8); // atime, mtime
    *length = get64(&s);
    *is_dir = mode & DMDIR;
    return get_str(&s, name, name_len) && get_str(&s, &skip, &skip_len) &&
           get_str(&s, &skip, &skip_len) && get_str(&s, &skip, &skip_len) &&
           body_done(&s);
}

int sf_p9c_getattr(SfP9Client *c, const char *path, bool *is_dir,
                   uint64_t *size)
{
    Walk w;
    int rc = check_path(path);
    if (rc || (rc = walk_begin(c, path, &w)))
        return rc;
    size_t pos = begin(c, SF_P9_TSTAT);
    if (!put32(c, &pos, WORK_FID))
        return broken(c);
    if ((rc = send_req(c, pos)) || (rc = send_clunk(c)) ||
        (rc = walk_end(c, &w, 2)))
        return rc;
    Body b;
    if ((rc = reply(c, SF_P9_RSTAT, &b)))
        return clunk_end(c, rc);
    const uint8_t *p = take(&b, 2), *name = NULL;
    size_t name_len = 0;
    uint64_t length = 0;
    bool dir = false;
    if (!p || le16(p) != b.len - 2 ||
        !get_stat(&b, &name, &name_len, &dir, &length) || !body_done(&b))
        return broken(c);
    *is_dir = dir;
    *size = dir ? 0 : length;
    return clunk_end(c, 0);
}

int sf_p9c_readdir(SfP9Client *c, const char *path, SfP9Fill fill, void *arg)
{
    Walk w;
    int rc = check_path(path);
    if (rc || (rc = walk_begin(c, path, &w)))
        return rc;
    uint32_t count = c->msize - 11;
    if ((rc = send_open(c, 0)) || (rc = send_read(c, 0, count)) ||
        (rc = walk_end(c, &w, 2)))
        return rc;
    const uint8_t *data = NULL;
    uint32_t got = 0;
    rc = open_end(c);
    rc = first(rc, read_end(c, count, &data, &got));
    if (!w.is_dir)
        rc = -ENOTDIR; // a file opens and reads too
    uint64_t offset = 0;
    while (!rc && got) {
        offset += got;
        Body b = {data, got, 0, true};
        while (b.pos < b.len) {
            const uint8_t *name = NULL;
            size_t name_len = 0;
            bool child_dir = false;
            uint64_t length = 0;
            char text[NAME_LEN_MAX + 1];
            if (!get_stat(&b, &name, &name_len, &child_dir, &length) ||
                !name_len || name_len > NAME_LEN_MAX ||
                memchr(name, '/', name_len) || memchr(name, 0, name_len))
                return broken(c);
            memcpy(text, name, name_len);
            text[name_len] = 0;
            if (fill(arg, text, child_dir, child_dir ? 0 : length))
                return clunk(c, 0);
        }
        if ((rc = send_read(c, offset, count)))
            return rc;
        rc = read_end(c, count, &data, &got);
    }
    return clunk(c, rc);
}

int sf_p9c_open(SfP9Client *c, const char *path, int flags)
{
    Walk w;
    int rc = check_path(path);
    if (rc || (rc = walk_begin(c, path, &w)))
        return rc;
    int access = flags & O_ACCMODE;
    // Linux libfuse3 enables atomic O_TRUNC: the kernel sends no setattr.
    // semfsd refuses to open a directory for writing, so this cannot harm one.
    bool trunc = (flags & O_TRUNC) && access != O_RDONLY;
    if ((trunc && (rc = send_open(c, (access == O_WRONLY ? 1 : 2) |
                                         SF_P9_OTRUNC))) ||
        (rc = send_clunk(c)) || (rc = walk_end(c, &w, trunc ? 2 : 1)))
        return rc;
    rc = trunc ? open_end(c) : 0;
    if (w.is_dir && access != O_RDONLY)
        rc = -EISDIR;
    return clunk_end(c, rc);
}

int sf_p9c_read(SfP9Client *c, const char *path, uint64_t offset, void *buf,
                size_t len, size_t *got)
{
    Walk w;
    int rc = check_path(path);
    *got = 0;
    if (rc || (rc = walk_begin(c, path, &w)))
        return rc;
    size_t max = c->msize - 11;
    uint32_t chunk = (uint32_t)(len < max ? len : max);
    // One reply covers len: the clunk goes with it. A short Rread there is
    // returned as is, which direct_io passes on as a short read.
    bool once = len <= max;
    if ((rc = send_open(c, 0)) || (rc = send_read(c, offset, chunk)) ||
        (once && (rc = send_clunk(c))) ||
        (rc = walk_end(c, &w, once ? 3 : 2)))
        return rc;
    const uint8_t *data = NULL;
    uint32_t n = 0;
    rc = open_end(c);
    rc = first(rc, read_end(c, chunk, &data, &n));
    if (w.is_dir)
        rc = -EISDIR; // a folder opens and reads too
    size_t done = 0;
    if (!rc) {
        memcpy(buf, data, n);
        done = n;
    }
    while (!rc && !once && n && done < len) {
        chunk = (uint32_t)(len - done < max ? len - done : max);
        if ((rc = send_read(c, offset + done, chunk)))
            return rc;
        if (!(rc = read_end(c, chunk, &data, &n))) {
            memcpy((uint8_t *)buf + done, data, n);
            done += n;
        }
    }
    rc = once ? clunk_end(c, rc) : clunk(c, rc);
    if (!rc)
        *got = done;
    return rc;
}

static int send_write(SfP9Client *c, uint64_t offset, const void *data,
                      size_t len)
{
    size_t pos = begin(c, SF_P9_TWRITE);
    return put32(c, &pos, WORK_FID) && put64(c, &pos, offset) &&
                   put32(c, &pos, (uint32_t)len) && put(c, &pos, data, len)
               ? send_req(c, pos)
               : broken(c);
}

int sf_p9c_write(SfP9Client *c, const char *path, uint64_t offset,
                 const void *buf, size_t len)
{
    int rc = check_path(path);
    if (rc)
        return rc;
    // Each piece is walk, open, write and clunk in one round trip; a short
    // Rwrite (legal) sends the rest as another. A failure after a piece was
    // staged returns that count, as write(2) does.
    size_t done = 0;
    do {
        size_t chunk = len - done < c->msize - 23 ? len - done
                                                  : c->msize - 23;
        Walk w;
        if ((rc = walk_begin(c, path, &w)) || (rc = send_open(c, 1)) ||
            (chunk && (rc = send_write(c, offset + done,
                                       (const uint8_t *)buf + done, chunk))) ||
            (rc = send_clunk(c)) || (rc = walk_end(c, &w, chunk ? 3 : 2)))
            return done ? (int)done : rc;
        rc = open_end(c);
        uint32_t n = 0;
        if (chunk) {
            Body b;
            int wrc = reply(c, SF_P9_RWRITE, &b);
            if (!wrc) {
                n = get32(&b);
                if (!body_done(&b) || n > chunk) {
                    int failed = broken(c);
                    return done ? (int)done : failed;
                }
                if (!n) // no progress: report it instead of looping
                    wrc = -EIO;
            }
            rc = first(rc, wrc);
        }
        if (w.is_dir)
            rc = -EISDIR; // semfsd refused the open: nothing was written
        if ((rc = clunk_end(c, rc)))
            return done ? (int)done : rc;
        done += n;
    } while (done < len);
    return (int)done;
}

static int send_wstat(SfP9Client *c, const char *name, size_t name_len,
                      uint64_t length)
{
    // Blank stat (stat(5)): all ~0 and empty strings mean "do not change".
    size_t pos = begin(c, SF_P9_TWSTAT);
    uint16_t stat_len = (uint16_t)(2 + 4 + 13 + 4 + 4 + 4 + 8 + 8 + name_len);
    bool ok = put32(c, &pos, WORK_FID) && put16(c, &pos, stat_len + 2) &&
              put16(c, &pos, stat_len) && put16(c, &pos, 0xffff) &&
              put32(c, &pos, UINT32_MAX) && put8(c, &pos, 0xff) &&
              put32(c, &pos, UINT32_MAX) && put64(c, &pos, UINT64_MAX) &&
              put32(c, &pos, UINT32_MAX) && put32(c, &pos, UINT32_MAX) &&
              put32(c, &pos, UINT32_MAX) && put64(c, &pos, length) &&
              put_str(c, &pos, name, name_len) && put_str(c, &pos, "", 0) &&
              put_str(c, &pos, "", 0) && put_str(c, &pos, "", 0);
    return ok ? send_req(c, pos) : broken(c);
}

// Walk, wstat and clunk in one round trip.
static int walk_wstat(SfP9Client *c, const char *path, const char *name,
                      uint64_t length)
{
    Walk w;
    int rc;
    if ((rc = walk_begin(c, path, &w)) ||
        (rc = send_wstat(c, name, strlen(name), length)) ||
        (rc = send_clunk(c)) || (rc = walk_end(c, &w, 2)))
        return rc;
    rc = reply_empty(c, SF_P9_RWSTAT);
    if (length != UINT64_MAX && w.is_dir)
        rc = -EISDIR; // semfsd does not truncate a directory
    return clunk_end(c, rc);
}

int sf_p9c_truncate(SfP9Client *c, const char *path, uint64_t size)
{
    int rc = check_path(path);
    if (rc)
        return rc;
    if (size == UINT64_MAX) // ~0 means "keep the length" in wstat
        return -EFBIG;
    return walk_wstat(c, path, "", size);
}

// Splits "/a/b" into parent "/a" (in buf) and name "b".
static int split(const char *path, char *parent, const char **name)
{
    int rc = check_path(path);
    if (rc)
        return rc;
    const char *slash = strrchr(path, '/');
    if (!slash[1])
        return -EEXIST; // the root
    size_t len = slash == path ? 1 : (size_t)(slash - path);
    memcpy(parent, path, len);
    parent[len] = 0;
    *name = slash + 1;
    return 0;
}

int sf_p9c_create(SfP9Client *c, const char *path, bool dir)
{
    char parent[SF_P9_PATH_MAX];
    const char *name = NULL;
    Walk w;
    int rc = split(path, parent, &name);
    if (rc || (rc = walk_begin(c, parent, &w)))
        return rc;
    // Tcreate turns WORK_FID into the new file; the clunk is the same.
    size_t pos = begin(c, SF_P9_TCREATE);
    if (!put32(c, &pos, WORK_FID) || !put_str(c, &pos, name, strlen(name)) ||
        !put32(c, &pos, dir ? DMDIR | 0755 : 0644) || !put8(c, &pos, 0))
        return broken(c);
    if ((rc = send_req(c, pos)) || (rc = send_clunk(c)) ||
        (rc = walk_end(c, &w, 2)))
        return rc;
    Body b;
    rc = reply(c, SF_P9_RCREATE, &b);
    if (!rc) {
        (void)take(&b, 17); // qid, iounit
        if (!body_done(&b))
            return broken(c);
    }
    if (!w.is_dir)
        rc = -ENOTDIR; // semfsd refused a file as the parent
    return clunk_end(c, rc);
}

static int remove_node(SfP9Client *c, const char *path, bool want_dir)
{
    Walk w;
    int rc = check_path(path);
    if (rc || (rc = walk_begin(c, path, &w)))
        return rc;
    // rmdir lists the folder in the same round trip as the walk; unlink
    // must see the type before its Tremove, which would take a folder too.
    if (want_dir &&
        ((rc = send_open(c, 0)) || (rc = send_read(c, 0, c->msize - 11))))
        return rc;
    if ((rc = walk_end(c, &w, want_dir ? 2 : 0)))
        return rc;
    if (want_dir) {
        const uint8_t *data = NULL;
        uint32_t got = 0;
        rc = open_end(c);
        rc = first(rc, read_end(c, c->msize - 11, &data, &got));
        if (!rc && w.is_dir && got)
            rc = -ENOTEMPTY;
    }
    if (w.is_dir != want_dir)
        rc = want_dir ? -ENOTDIR : -EISDIR;
    if (rc)
        return clunk(c, rc);
    // Tremove clunks the fid whether or not it succeeds.
    size_t pos = begin(c, SF_P9_TREMOVE);
    if (!put32(c, &pos, WORK_FID))
        return clunk(c, -EIO);
    return rpc_empty(c, pos, SF_P9_RREMOVE);
}

int sf_p9c_unlink(SfP9Client *c, const char *path)
{
    return remove_node(c, path, false);
}

int sf_p9c_rmdir(SfP9Client *c, const char *path)
{
    return remove_node(c, path, true);
}

// 0 when path exists: walk and clunk in one round trip.
static int probe(SfP9Client *c, const char *path)
{
    Walk w;
    int rc;
    if ((rc = walk_begin(c, path, &w)) || (rc = send_clunk(c)) ||
        (rc = walk_end(c, &w, 1)))
        return rc;
    return clunk_end(c, 0);
}

int sf_p9c_rename(SfP9Client *c, const char *from, const char *to,
                  bool noreplace)
{
    char from_parent[SF_P9_PATH_MAX], to_parent[SF_P9_PATH_MAX];
    const char *from_name = NULL, *to_name = NULL;
    int rc = split(from, from_parent, &from_name);
    if (rc || (rc = split(to, to_parent, &to_name)))
        return rc == -EEXIST ? -EBUSY : rc;
    // semfsd replaces an existing name in one step: only NOREPLACE needs a
    // look first. Another node could still create the name in between.
    if (noreplace) {
        if ((rc = probe(c, from)))
            return rc;
        rc = probe(c, to);
        if (rc != -ENOENT)
            return rc ? rc : -EEXIST;
    }
    // semfsd takes a name starting with '/' as an absolute target.
    const char *name = strcmp(from_parent, to_parent) ? to : to_name;
    return walk_wstat(c, from, name, UINT64_MAX);
}
