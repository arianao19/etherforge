#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700 // glibc < 2.12 shows pread/mkstemp only with XSI
#include "nfs.h"
#include "p9.h"

#undef NDEBUG // checks have side effects: never compile them out
#include <assert.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include "os.h" // no fork: semfsd is started with os_spawn
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

// End to end: a real semfsd with --nfs-port, RPC over TCP (no kernel
// mount), and the 9P socket of the same daemon on the same state.

static uint8_t msg[SF_NFS_MAX_CALL + 8];
static uint8_t in[SF_NFS_MAX_REPLY + 8];
static size_t msg_len, in_len, rpos;
static uint32_t xid = 7;
static char semfsd_log[64];

static void sleep_ms(unsigned ms)
{
    struct timespec t = {(time_t)(ms / 1000), (long)(ms % 1000) * 1000000L};
    nanosleep(&t, NULL);
}

static void w32(uint32_t v)
{
    assert(msg_len + 4 <= sizeof msg);
    msg[msg_len++] = (uint8_t)(v >> 24);
    msg[msg_len++] = (uint8_t)(v >> 16);
    msg[msg_len++] = (uint8_t)(v >> 8);
    msg[msg_len++] = (uint8_t)v;
}

static void wopaque(const void *data, size_t len)
{
    w32((uint32_t)len);
    memcpy(msg + msg_len, data, len);
    msg_len += len;
    while (msg_len % 4)
        msg[msg_len++] = 0;
}

// Record mark placeholder, then the call header with AUTH_NONE.
static void begin(uint32_t prog, uint32_t vers, uint32_t proc)
{
    msg_len = 4;
    w32(++xid);
    w32(0);
    w32(2);
    w32(prog);
    w32(vers);
    w32(proc);
    w32(0);
    w32(0);
    w32(0);
    w32(0);
}

static void mark(void)
{
    uint32_t m = UINT32_C(0x80000000) | (uint32_t)(msg_len - 4);
    for (unsigned i = 0; i < 4; i++)
        msg[i] = (uint8_t)(m >> (24 - 8 * i));
}

static void send_all(int fd, const void *data, size_t len)
{
    const uint8_t *p = data;
    while (len) {
        ssize_t n = send(fd, p, len, 0);
        assert(n > 0);
        p += n;
        len -= (size_t)n;
    }
}

static bool recv_exact(int fd, uint8_t *data, size_t len)
{
    while (len) {
        ssize_t n = recv(fd, data, len, 0);
        if (n <= 0)
            return false;
        data += n;
        len -= (size_t)n;
    }
    return true;
}

static uint32_t r32(void)
{
    assert(rpos + 4 <= in_len);
    const uint8_t *p = in + rpos;
    rpos += 4;
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 |
           p[3];
}

// One reply record; checks the xid and that the call was accepted.
static void recv_reply(int fd, uint32_t want_xid)
{
    uint8_t head[4];
    assert(recv_exact(fd, head, 4));
    in_len = ((size_t)head[0] << 24 | (size_t)head[1] << 16 |
              (size_t)head[2] << 8 | head[3]) & 0x7fffffffu;
    assert(head[0] & 0x80 && in_len <= sizeof in);
    assert(recv_exact(fd, in, in_len));
    rpos = 0;
    assert(r32() == want_xid && r32() == 1 && r32() == 0);
    assert(r32() == 0 && r32() == 0 && r32() == 0);
}

static void call(int fd)
{
    mark();
    send_all(fd, msg, msg_len);
    recv_reply(fd, xid);
}

static void skip(size_t bytes)
{
    assert(rpos + bytes <= in_len);
    rpos += bytes;
}

static size_t ropaque(uint8_t *out, size_t cap)
{
    size_t len = r32();
    assert(len <= cap && rpos + len <= in_len);
    memcpy(out, in + rpos, len);
    rpos += (len + 3) & ~(size_t)3;
    return len;
}

static void skip_post_attr(void)
{
    if (r32())
        skip(84);
}

static void skip_wcc(void)
{
    if (r32())
        skip(24);
    skip_post_attr();
}

typedef struct {
    uint8_t bytes[64];
    size_t len;
} Fh;

static Fh mount_root(int fd)
{
    begin(SF_RPC_PROG_MOUNT, 3, 1);
    wopaque("/", 1);
    call(fd);
    assert(r32() == 0);
    Fh fh;
    fh.len = ropaque(fh.bytes, sizeof fh.bytes);
    return fh;
}

static uint32_t create(int fd, const Fh *dir, const char *name, Fh *out)
{
    begin(SF_RPC_PROG_NFS, 3, 8);
    wopaque(dir->bytes, dir->len);
    wopaque(name, strlen(name));
    w32(0); // UNCHECKED, empty sattr3
    for (unsigned i = 0; i < 6; i++)
        w32(0);
    call(fd);
    uint32_t status = r32();
    if (!status) {
        assert(r32() == 1);
        out->len = ropaque(out->bytes, sizeof out->bytes);
    }
    return status;
}

static uint32_t lookup(int fd, const Fh *dir, const char *name, Fh *out)
{
    begin(SF_RPC_PROG_NFS, 3, 3);
    wopaque(dir->bytes, dir->len);
    wopaque(name, strlen(name));
    call(fd);
    uint32_t status = r32();
    if (!status)
        out->len = ropaque(out->bytes, sizeof out->bytes);
    return status;
}

static uint64_t nfs_write(int fd, const Fh *fh, const char *text,
                          uint32_t stable)
{
    begin(SF_RPC_PROG_NFS, 3, 7);
    wopaque(fh->bytes, fh->len);
    w32(0);
    w32(0);
    w32((uint32_t)strlen(text));
    w32(stable);
    wopaque(text, strlen(text));
    call(fd);
    assert(r32() == 0);
    skip_wcc();
    assert(r32() == strlen(text) && r32() == (stable == 0 ? 0 : 2));
    uint64_t verf = (uint64_t)r32() << 32;
    return verf | r32();
}

static size_t nfs_read(int fd, const Fh *fh, char *out, size_t cap)
{
    begin(SF_RPC_PROG_NFS, 3, 6);
    wopaque(fh->bytes, fh->len);
    w32(0);
    w32(0);
    w32((uint32_t)cap);
    call(fd);
    if (r32())
        return (size_t)-1;
    skip_post_attr();
    (void)r32();
    assert(r32() == 1); // eof
    return ropaque((uint8_t *)out, cap);
}

// 9P2000 over the daemon's unix socket.
static uint8_t p9[8192];

static size_t p9_rpc(int fd, size_t len, uint8_t want)
{
    for (unsigned i = 0; i < 4; i++)
        p9[i] = (uint8_t)(len >> (8 * i));
    send_all(fd, p9, len);
    assert(recv_exact(fd, p9, 4));
    size_t size = (size_t)p9[0] | (size_t)p9[1] << 8 | (size_t)p9[2] << 16 |
                  (size_t)p9[3] << 24;
    assert(size >= 7 && size <= sizeof p9 && recv_exact(fd, p9 + 4, size - 4));
    assert(p9[4] == want);
    return size;
}

static size_t p9_head(uint8_t type)
{
    p9[4] = type;
    p9[5] = p9[6] = 0;
    return 7;
}

static void p9_put(size_t *pos, uint64_t v, unsigned bytes)
{
    for (unsigned i = 0; i < bytes; i++)
        p9[(*pos)++] = (uint8_t)(v >> (8 * i));
}

static void p9_str(size_t *pos, const char *text)
{
    p9_put(pos, strlen(text), 2);
    memcpy(p9 + *pos, text, strlen(text));
    *pos += strlen(text);
}

static int p9_connect(const char *path)
{
    struct sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    memcpy(a.sun_path, path, strlen(path));
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    assert(fd >= 0 && connect(fd, (struct sockaddr *)&a, sizeof a) == 0);
    size_t pos = p9_head(SF_P9_TVERSION);
    p9_put(&pos, sizeof p9, 4);
    p9_str(&pos, "9P2000");
    p9_rpc(fd, pos, SF_P9_RVERSION);
    pos = p9_head(SF_P9_TATTACH);
    p9_put(&pos, 1, 4);
    p9_put(&pos, SF_P9_NOFID, 4);
    p9_str(&pos, "");
    p9_str(&pos, "");
    p9_rpc(fd, pos, SF_P9_RATTACH);
    return fd;
}

static void p9_walk_open(int fd, uint32_t fid, const char *name, uint8_t mode)
{
    size_t pos = p9_head(SF_P9_TWALK);
    p9_put(&pos, 1, 4);
    p9_put(&pos, fid, 4);
    p9_put(&pos, 1, 2);
    p9_str(&pos, name);
    p9_rpc(fd, pos, SF_P9_RWALK);
    pos = p9_head(SF_P9_TOPEN);
    p9_put(&pos, fid, 4);
    p9_put(&pos, mode, 1);
    p9_rpc(fd, pos, SF_P9_ROPEN);
}

static size_t p9_read(int fd, uint32_t fid, char *out, size_t cap)
{
    size_t pos = p9_head(SF_P9_TREAD);
    p9_put(&pos, fid, 4);
    p9_put(&pos, 0, 8);
    p9_put(&pos, cap, 4);
    p9_rpc(fd, pos, SF_P9_RREAD);
    size_t n = (size_t)p9[7] | (size_t)p9[8] << 8;
    assert(n <= cap);
    memcpy(out, p9 + 11, n <= cap ? n : cap); // mingw: assert may return
    return n;
}

static void p9_create_write(int fd, uint32_t fid, const char *name,
                            const char *text)
{
    size_t pos = p9_head(SF_P9_TWALK);
    p9_put(&pos, 1, 4);
    p9_put(&pos, fid, 4);
    p9_put(&pos, 0, 2);
    p9_rpc(fd, pos, SF_P9_RWALK);
    pos = p9_head(SF_P9_TCREATE);
    p9_put(&pos, fid, 4);
    p9_str(&pos, name);
    p9_put(&pos, 0644, 4);
    p9_put(&pos, 1, 1);
    p9_rpc(fd, pos, SF_P9_RCREATE);
    pos = p9_head(SF_P9_TWRITE);
    p9_put(&pos, fid, 4);
    p9_put(&pos, 0, 8);
    p9_put(&pos, strlen(text), 4);
    memcpy(p9 + pos, text, strlen(text));
    p9_rpc(fd, pos + strlen(text), SF_P9_RWRITE);
}

// Free for the daemon's TCP and UDP listeners: taken outside the range the
// OS hands to bind(0) and outgoing connects, as in test_daemon. On OpenBSD
// that range is below 49152; elsewhere it is higher than 2000.
static uint16_t free_port(void)
{
#ifdef __OpenBSD__
    enum { FIRST = 49152, COUNT = 16000 };
#else
    enum { FIRST = 2000, COUNT = 8000 };
#endif
    static unsigned next;
    if (!next)
        next = (unsigned)getpid() * 2654435761u ^ (unsigned)time(NULL);
    for (;;) {
        uint16_t port = (uint16_t)(FIRST + next++ % COUNT);
        struct sockaddr_in a;
        memset(&a, 0, sizeof a);
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(UINT32_C(0x7f000001));
        a.sin_port = htons(port);
        int udp = socket(AF_INET, SOCK_DGRAM, 0);
        int tcp = socket(AF_INET, SOCK_STREAM, 0);
        bool ok = udp >= 0 && tcp >= 0 &&
                  bind(udp, (const struct sockaddr *)&a, sizeof a) == 0 &&
                  bind(tcp, (const struct sockaddr *)&a, sizeof a) == 0;
        if (udp >= 0)
            close(udp);
        if (tcp >= 0)
            close(tcp);
        if (ok)
            return port;
    }
}

static void print_log(void)
{
    char text[256];
    FILE *file = fopen(semfsd_log, "r");
    if (!file)
        return;
    size_t got = fread(text, 1, sizeof text, file);
    fclose(file);
    if (got && fwrite(text, 1, got, stderr) != got)
        fprintf(stderr, "semfsd log write failed\n");
}

static int nfs_connect(uint16_t port)
{
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(UINT32_C(0x7f000001));
    a.sin_port = htons(port);
    for (unsigned i = 0; i < 500; i++) {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        assert(fd >= 0);
        if (connect(fd, (struct sockaddr *)&a, sizeof a) == 0)
            return fd;
        close(fd);
        sleep_ms(10);
    }
    print_log();
    assert(!"semfsd NFS port never opened");
    return -1;
}

// portmap over UDP answers GETPORT; other programs get no reply.
static void check_udp(uint16_t port)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(UINT32_C(0x7f000001));
    a.sin_port = htons(port);
    assert(fd >= 0 && connect(fd, (struct sockaddr *)&a, sizeof a) == 0);
    begin(SF_RPC_PROG_NFS, 3, 0);
    send_all(fd, msg + 4, msg_len - 4);
    begin(SF_RPC_PROG_PORTMAP, 2, 3);
    w32(SF_RPC_PROG_MOUNT);
    w32(3);
    w32(6);
    w32(0);
    send_all(fd, msg + 4, msg_len - 4);
    struct pollfd p = {fd, POLLIN, 0};
    assert(poll(&p, 1, 5000) == 1);
    ssize_t got = recv(fd, in, sizeof in, 0);
    assert(got > 0);
    in_len = (size_t)got;
    rpos = 0;
    assert(r32() == xid); // the NFS call before it got nothing
    assert(r32() == 1 && r32() == 0 && r32() == 0 && r32() == 0 &&
           r32() == 0 && r32() == port && rpos == in_len);
    close(fd);
}

static pid_t start(const char *wal, const char *sock, uint16_t port)
{
    char port_text[8];
    snprintf(port_text, sizeof port_text, "%u", port);
    fflush(NULL);
#ifdef _WIN32
    char *args[] = {"semfsd", "--wal", (char *)wal, "--socket", (char *)sock,
                    "--nfs-port", port_text, NULL};
    int log = open(semfsd_log, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    assert(log >= 0);
    pid_t pid = os_spawn("./semfsd", args, -1, -1, log);
    assert(pid >= 0 && close(log) == 0);
#else
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        int log = open(semfsd_log, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (log < 0 || dup2(log, STDERR_FILENO) < 0)
            _exit(127);
        if (log != STDERR_FILENO)
            close(log);
        alarm(120); // survives execv: an aborted test leaves no daemon
        execl("./semfsd", "semfsd", "--wal", wal, "--socket", sock,
              "--nfs-port", port_text, (char *)NULL);
        _exit(127);
    }
#endif
    return pid;
}

static void stop(pid_t pid)
{
    int status = 0;
    assert(kill(pid, SIGTERM) == 0 && waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

// The connection is closed by the daemon (EOF), not left hanging.
static void expect_closed(int fd)
{
    struct pollfd p = {fd, POLLIN, 0};
    assert(poll(&p, 1, 5000) == 1);
    uint8_t byte;
    assert(recv(fd, &byte, 1, 0) <= 0);
    close(fd);
}

int main(void)
{
    char wal[] = "/tmp/semfsd-nfs-XXXXXX";
    int tmp = mkstemp(wal);
    assert(tmp >= 0 && close(tmp) == 0 && unlink(wal) == 0);
    char sock[40];
    snprintf(sock, sizeof sock, "%s.sock", wal);
    snprintf(semfsd_log, sizeof semfsd_log, "%s.log", wal);
    uint16_t port = free_port();
    pid_t pid = start(wal, sock, port);
    int fd = nfs_connect(port);

    // NULL, then MOUNT, CREATE, WRITE over TCP.
    begin(SF_RPC_PROG_NFS, 3, 0);
    call(fd);
    assert(rpos == in_len);
    check_udp(port);
    Fh root = mount_root(fd), file;
    assert(create(fd, &root, "shared.txt", &file) == 0);
    uint64_t verf = nfs_write(fd, &file, "written over nfs", 0);

    // The 9P socket of the same daemon reads it back: one shared state.
    int p9fd = p9_connect(sock);
    char text[64];
    p9_walk_open(p9fd, 2, "shared.txt", 0);
    size_t n = p9_read(p9fd, 2, text, sizeof text);
    assert(n == 16 && !memcmp(text, "written over nfs", 16));
    // And a 9P write is visible over NFS.
    p9_create_write(p9fd, 3, "from9p", "written over 9p");
    Fh other;
    assert(lookup(fd, &root, "from9p", &other) == 0);
    assert(nfs_read(fd, &other, text, sizeof text) == 15 &&
           !memcmp(text, "written over 9p", 15));

    // An NFS UNSTABLE write and a 9P write to one path share the node's
    // session: each sees the other's staged bytes and one clunk commits both.
    Fh both;
    assert(create(fd, &root, "both.txt", &both) == 0);
    (void)nfs_write(fd, &both, "hello", 0); // UNSTABLE, staged
    p9_walk_open(p9fd, 4, "both.txt", 1);
    size_t ppos = p9_head(SF_P9_TWRITE);
    p9_put(&ppos, 4, 4);
    p9_put(&ppos, 5, 8);
    p9_put(&ppos, 6, 4);
    memcpy(p9 + ppos, " world", 6);
    ppos += 6;
    p9_rpc(p9fd, ppos, SF_P9_RWRITE);
    char both_text[32];
    assert(nfs_read(fd, &both, both_text, sizeof both_text) == 11 &&
           !memcmp(both_text, "hello world", 11));
    p9_walk_open(p9fd, 5, "both.txt", 0);
    n = p9_read(p9fd, 5, text, sizeof text);
    assert(n == 11 && !memcmp(text, "hello world", 11));
    ppos = p9_head(SF_P9_TCLUNK);
    p9_put(&ppos, 4, 4);
    p9_rpc(p9fd, ppos, SF_P9_RCLUNK); // commits the shared session
    p9_walk_open(p9fd, 6, "both.txt", 0);
    n = p9_read(p9fd, 6, text, sizeof text);
    assert(n == 11 && !memcmp(text, "hello world", 11));

    // A call split over two fragments, sent with a second call in one go.
    begin(SF_RPC_PROG_NFS, 3, 3);
    wopaque(root.bytes, root.len);
    wopaque("from9p", 6);
    size_t first = 16, body = msg_len - 4;
    static uint8_t burst[512];
    size_t b = 0;
    uint32_t m = (uint32_t)first;
    for (unsigned i = 0; i < 4; i++)
        burst[b++] = (uint8_t)(m >> (24 - 8 * i));
    memcpy(burst + b, msg + 4, first);
    b += first;
    m = UINT32_C(0x80000000) | (uint32_t)(body - first);
    for (unsigned i = 0; i < 4; i++)
        burst[b++] = (uint8_t)(m >> (24 - 8 * i));
    memcpy(burst + b, msg + 4 + first, body - first);
    b += body - first;
    uint32_t lookup_xid = xid;
    begin(SF_RPC_PROG_NFS, 3, 0);
    mark();
    memcpy(burst + b, msg, msg_len);
    b += msg_len;
    send_all(fd, burst, b);
    recv_reply(fd, lookup_xid);
    assert(r32() == 0);
    recv_reply(fd, xid);

    // Restart: handles stay valid, the write verifier changes.
    close(fd);
    close(p9fd);
    stop(pid);
    pid = start(wal, sock, port);
    fd = nfs_connect(port);
    assert(nfs_read(fd, &file, text, sizeof text) == 16 &&
           !memcmp(text, "written over nfs", 16));
    assert(nfs_write(fd, &file, "again", 2) != verf);
    // COMMIT returns the same verifier as this run's writes.
    uint64_t now = nfs_write(fd, &file, "again", 1);
    begin(SF_RPC_PROG_NFS, 3, 21);
    wopaque(file.bytes, file.len);
    w32(0);
    w32(0);
    w32(0);
    call(fd);
    assert(r32() == 0);
    skip_wcc();
    uint64_t commit_verf = (uint64_t)r32() << 32;
    commit_verf |= r32();
    assert(commit_verf == now);

    // Hostile input closes only that connection.
    static uint8_t junk[8] = {0x7f, 0xff, 0xff, 0xff}; // fragment too large
    send_all(fd, junk, 4);
    expect_closed(fd);
    fd = nfs_connect(port);
    begin(SF_RPC_PROG_NFS, 3, 0);
    msg[11] = 1; // a REPLY, not a call
    mark();
    send_all(fd, msg, msg_len);
    expect_closed(fd);
    fd = nfs_connect(port);
    // More clients than slots: the extra one waits, the others still work.
    int extra[5];
    for (unsigned i = 0; i < 5; i++)
        extra[i] = nfs_connect(port);
    for (unsigned i = 0; i < 5; i++)
        close(extra[i]);
    assert(nfs_read(fd, &file, text, sizeof text) == 16 && !memcmp(text, "again", 5));
    close(fd);
    stop(pid);

    // --nfs-port is checked like the other ports.
    const char *bad[] = {"0", "65536", "x", ""};
    for (unsigned i = 0; i < 4; i++) {
        fflush(NULL);
#ifdef _WIN32
        char *args[] = {"semfsd", "--wal", (char *)wal, "--socket",
                        (char *)sock, "--nfs-port", (char *)bad[i], NULL};
        int null = open("/dev/null", O_WRONLY);
        pid_t child = os_spawn("./semfsd", args, -1, -1, null);
        assert(null >= 0 && child >= 0 && close(null) == 0);
#else
        pid_t child = fork();
        assert(child >= 0);
        if (!child) {
            if (!freopen("/dev/null", "w", stderr))
                _exit(127);
            execl("./semfsd", "semfsd", "--wal", wal, "--socket", sock,
                  "--nfs-port", bad[i], (char *)NULL);
            _exit(127);
        }
#endif
        int status = 0;
        assert(waitpid(child, &status, 0) == child && WIFEXITED(status) &&
               WEXITSTATUS(status) == 2);
    }
    // A port already taken: refuse to start, leave nothing behind.
    int busy = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(UINT32_C(0x7f000001));
    socklen_t a_len = sizeof a;
    assert(busy >= 0 && bind(busy, (struct sockaddr *)&a, sizeof a) == 0 &&
           listen(busy, 1) == 0 &&
           getsockname(busy, (struct sockaddr *)&a, &a_len) == 0);
    pid = start(wal, sock, ntohs(a.sin_port));
    int status = 0;
    assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) &&
           WEXITSTATUS(status) == 1);
    assert(access(sock, F_OK) != 0);
    close(busy);

    char epoch[48];
    snprintf(epoch, sizeof epoch, "%s.epoch", wal);
    unlink(epoch);
    unlink(semfsd_log);
    assert(unlink(wal) == 0);
    puts("test_nfs_daemon: ok");
    return 0;
}
