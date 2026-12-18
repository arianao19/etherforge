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

enum { ROOT_FID = 0, WORK_FID = 1, MAX_WELEM = 16, NAME_LEN_MAX = 255 };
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
               {"Invalid argument", EINVAL}};
    for (size_t i = 0; i < sizeof map / sizeof map[0]; i++)
        if (strlen(map[i].text) == len && !memcmp(map[i].text, text, len))
            return -map[i].code;
    return -EIO;
}

// Sends tx[0..len) and reads the reply into rx. 0: a reply of type want,
// body at rx + 7. Rerror: its errno, connection kept. Anything else drops
// the connection: after a lost or malformed reply the session state is
// unknown.
static int rpc(SfP9Client *c, size_t len, uint8_t want, Body *body)
{
    if (c->fd < 0)
        return -ENOTCONN;
    c->tx[0] = (uint8_t)len;
    c->tx[1] = (uint8_t)(len >> 8);
    c->tx[2] = (uint8_t)(len >> 16);
    c->tx[3] = (uint8_t)(len >> 24);
    int64_t deadline = now_ms() + c->timeout_ms;
    if (!send_all(c, c->tx, len, deadline) ||
        !recv_all(c, c->rx, 4, deadline))
        return broken(c);
    uint32_t size = le32(c->rx);
    if (size < 7 || size > c->msize ||
        !recv_all(c, c->rx + 4, size - 4, deadline) ||
        le16(c->rx + 5) != le16(c->tx + 5))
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

// Replies with no body (Rclunk, Rremove, Rwstat).
static int rpc_empty(SfP9Client *c, size_t len, uint8_t want)
{
    Body b;
    int rc = rpc(c, len, want, &b);
    return rc || body_done(&b) ? rc : broken(c);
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
    return 0;
}

void sf_p9c_init(SfP9Client *c, const char *socket_path, int timeout_ms)
{
    c->fd = -1;
    c->path = socket_path;
    c->timeout_ms = timeout_ms > 0 ? timeout_ms : 1;
    c->msize = SF_P9_MAX_MSG;
    c->tag = 0;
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

static int clunk(SfP9Client *c, int rc)
{
    if (c->fd < 0)
        return rc ? rc : -EIO;
    size_t pos = begin(c, SF_P9_TCLUNK);
    int done = put32(c, &pos, WORK_FID) ? rpc_empty(c, pos, SF_P9_RCLUNK)
                                        : -EIO;
    if (done && c->fd >= 0)
        done = broken(c); // a refused clunk leaves the fid table unknown
    return rc ? rc : done;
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

static int open_work(SfP9Client *c, uint8_t mode)
{
    size_t pos = begin(c, SF_P9_TOPEN);
    Body b;
    if (!put32(c, &pos, WORK_FID) || !put8(c, &pos, mode))
        return -EIO;
    int rc = rpc(c, pos, SF_P9_ROPEN, &b);
    if (rc)
        return rc;
    (void)take(&b, 17); // qid, iounit
    return body_done(&b) ? 0 : broken(c);
}

static int read_work(SfP9Client *c, uint64_t offset, uint32_t count,
                     const uint8_t **data, uint32_t *got)
{
    size_t pos = begin(c, SF_P9_TREAD);
    Body b;
    if (!put32(c, &pos, WORK_FID) || !put64(c, &pos, offset) ||
        !put32(c, &pos, count))
        return -EIO;
    int rc = rpc(c, pos, SF_P9_RREAD, &b);
    if (rc)
        return rc;
    *got = get32(&b);
    *data = take(&b, *got);
    return body_done(&b) && *got <= count ? 0 : broken(c);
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
    bool dir = false;
    int rc = check_path(path);
    if (rc || (rc = walk(c, path, &dir)))
        return rc;
    size_t pos = begin(c, SF_P9_TSTAT);
    Body b;
    if (!put32(c, &pos, WORK_FID))
        return clunk(c, -EIO);
    if ((rc = rpc(c, pos, SF_P9_RSTAT, &b)))
        return clunk(c, rc);
    const uint8_t *p = take(&b, 2), *name = NULL;
    size_t name_len = 0;
    uint64_t length = 0;
    if (!p || le16(p) != b.len - 2 ||
        !get_stat(&b, &name, &name_len, &dir, &length) || !body_done(&b))
        return broken(c);
    *is_dir = dir;
    *size = dir ? 0 : length;
    return clunk(c, 0);
}

int sf_p9c_readdir(SfP9Client *c, const char *path, SfP9Fill fill, void *arg)
{
    bool dir = false;
    int rc = check_path(path);
    if (rc || (rc = walk(c, path, &dir)))
        return rc;
    if (!dir)
        return clunk(c, -ENOTDIR);
    if ((rc = open_work(c, 0)))
        return clunk(c, rc);
    uint64_t offset = 0;
    for (;;) {
        const uint8_t *data = NULL;
        uint32_t got = 0;
        if ((rc = read_work(c, offset, c->msize - 11, &data, &got)))
            return clunk(c, rc);
        if (!got)
            break;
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
    }
    return clunk(c, 0);
}

int sf_p9c_open(SfP9Client *c, const char *path, int flags)
{
    bool dir = false;
    int rc = check_path(path);
    if (rc || (rc = walk(c, path, &dir)))
        return rc;
    int access = flags & O_ACCMODE;
    if (dir && access != O_RDONLY)
        return clunk(c, -EISDIR);
    // Linux libfuse3 enables atomic O_TRUNC: the kernel sends no setattr.
    if ((flags & O_TRUNC) && access != O_RDONLY && !dir)
        rc = open_work(c, (access == O_WRONLY ? 1 : 2) | SF_P9_OTRUNC);
    return clunk(c, rc);
}

int sf_p9c_read(SfP9Client *c, const char *path, uint64_t offset, void *buf,
                size_t len, size_t *got)
{
    bool dir = false;
    int rc = check_path(path);
    *got = 0;
    if (rc || (rc = walk(c, path, &dir)))
        return rc;
    if (dir)
        return clunk(c, -EISDIR);
    if ((rc = open_work(c, 0)))
        return clunk(c, rc);
    size_t done = 0;
    while (done < len) {
        size_t chunk = len - done < c->msize - 11 ? len - done
                                                  : c->msize - 11;
        const uint8_t *data = NULL;
        uint32_t n = 0;
        if ((rc = read_work(c, offset + done, (uint32_t)chunk, &data, &n)))
            return clunk(c, rc);
        if (!n)
            break; // end of file
        memcpy((uint8_t *)buf + done, data, n);
        done += n;
    }
    *got = done;
    return clunk(c, 0);
}

int sf_p9c_write(SfP9Client *c, const char *path, uint64_t offset,
                 const void *buf, size_t len)
{
    bool dir = false;
    int rc = check_path(path);
    if (rc || (rc = walk(c, path, &dir)))
        return rc;
    if (dir)
        return clunk(c, -EISDIR);
    if ((rc = open_work(c, 1)))
        return clunk(c, rc);
    size_t done = 0;
    while (done < len) {
        size_t chunk = len - done < c->msize - 23 ? len - done
                                                  : c->msize - 23;
        size_t pos = begin(c, SF_P9_TWRITE);
        Body b;
        if (!put32(c, &pos, WORK_FID) || !put64(c, &pos, offset + done) ||
            !put32(c, &pos, (uint32_t)chunk) ||
            !put(c, &pos, (const uint8_t *)buf + done, chunk))
            return clunk(c, -EIO);
        if ((rc = rpc(c, pos, SF_P9_RWRITE, &b)))
            return clunk(c, rc);
        uint32_t n = get32(&b);
        if (!body_done(&b) || n > chunk)
            return broken(c);
        if (!n) // no progress: report it instead of looping
            return clunk(c, -EIO);
        done += n; // a short Rwrite is legal: send the rest
    }
    return clunk(c, 0);
}

static int wstat(SfP9Client *c, const char *name, size_t name_len,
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
    return ok ? rpc_empty(c, pos, SF_P9_RWSTAT) : -EIO;
}

int sf_p9c_truncate(SfP9Client *c, const char *path, uint64_t size)
{
    bool dir = false;
    int rc = check_path(path);
    if (rc || (rc = walk(c, path, &dir)))
        return rc;
    if (dir)
        return clunk(c, -EISDIR);
    if (size == UINT64_MAX) // ~0 means "keep the length" in wstat
        return clunk(c, -EFBIG);
    return clunk(c, wstat(c, "", 0, size));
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
    bool parent_dir = false;
    int rc = split(path, parent, &name);
    if (rc || (rc = walk(c, parent, &parent_dir)))
        return rc;
    if (!parent_dir)
        return clunk(c, -ENOTDIR);
    size_t pos = begin(c, SF_P9_TCREATE);
    Body b;
    if (!put32(c, &pos, WORK_FID) || !put_str(c, &pos, name, strlen(name)) ||
        !put32(c, &pos, dir ? DMDIR | 0755 : 0644) || !put8(c, &pos, 0))
        return clunk(c, -EIO);
    if ((rc = rpc(c, pos, SF_P9_RCREATE, &b)))
        return clunk(c, rc);
    (void)take(&b, 17); // qid, iounit; the fid is now the new file
    return body_done(&b) ? clunk(c, 0) : broken(c);
}

static int remove_node(SfP9Client *c, const char *path, bool want_dir)
{
    bool dir = false;
    int rc = check_path(path);
    if (rc || (rc = walk(c, path, &dir)))
        return rc;
    if (dir != want_dir)
        return clunk(c, want_dir ? -ENOTDIR : -EISDIR);
    if (dir) {
        const uint8_t *data = NULL;
        uint32_t got = 0;
        if ((rc = open_work(c, 0)) ||
            (rc = read_work(c, 0, c->msize - 11, &data, &got)))
            return clunk(c, rc);
        if (got)
            return clunk(c, -ENOTEMPTY);
    }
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

int sf_p9c_rename(SfP9Client *c, const char *from, const char *to,
                  bool noreplace)
{
    char from_parent[SF_P9_PATH_MAX], to_parent[SF_P9_PATH_MAX];
    const char *from_name = NULL, *to_name = NULL;
    bool from_dir = false, to_dir = false;
    int rc = split(from, from_parent, &from_name);
    if (rc || (rc = split(to, to_parent, &to_name)))
        return rc == -EEXIST ? -EBUSY : rc;
    if ((rc = walk(c, from, &from_dir)) || (rc = clunk(c, 0)))
        return rc;
    // semfsd replaces an existing name in one step: only NOREPLACE needs a
    // look first. Another node could still create the name in between.
    if (noreplace) {
        rc = walk(c, to, &to_dir);
        if (!rc)
            return (rc = clunk(c, 0)) ? rc : -EEXIST;
        if (rc != -ENOENT)
            return rc;
    }
    if ((rc = walk(c, from, &from_dir)))
        return rc;
    // semfsd takes a name starting with '/' as an absolute target.
    const char *name = strcmp(from_parent, to_parent) ? to : to_name;
    return clunk(c, wstat(c, name, strlen(name), UINT64_MAX));
}
