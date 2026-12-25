// The 9P socket of the real daemon: framing, partial and split frames,
// oversized or short frames, disconnects, and persistence through the WAL.
#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700 // glibc < 2.12 shows pread/mkstemp only with XSI
#include "p9_server.h"
#include "p9.h"
#include <signal.h>

#undef NDEBUG // checks have side effects: never compile them out
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include "os.h"
#else
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

static SfIndex index_state;
static uint8_t request[SF_P9_MAX_MSG];
static uint8_t response[SF_P9_MAX_MSG];
static int client_fd = -1;

static uint16_t get16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (uint16_t)p[1] << 8);
}

static uint32_t get32(const uint8_t *p)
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

static void send_all(const uint8_t *data, size_t len)
{
    size_t used = 0;
    while (used < len) {
        ssize_t n = send(client_fd, data + used, len - used, 0);
        assert(n > 0);
        used += (size_t)n;
    }
}

static void expect_closed(int fd)
{
    uint8_t byte = 0;
    ssize_t n;
    do {
        n = recv(fd, &byte, 1, 0);
    } while (n < 0 && errno == EINTR);
    assert(n <= 0);
}

static size_t recv_exact(uint8_t *data, size_t len)
{
    size_t got = 0;
    while (got < len) {
        ssize_t n = recv(client_fd, data + got, len - got, 0);
        if (n <= 0)
            break;
        got += (size_t)n;
    }
    return got;
}

static size_t exchange_split(size_t req_len, uint8_t expected_type,
                             uint16_t tag, bool split)
{
    if (split) {
        send_all(request, 2);
        nanosleep(&(struct timespec){0, 1000000}, NULL);
        send_all(request + 2, req_len - 2);
    } else {
        send_all(request, req_len);
    }
    assert(recv_exact(response, 7) == 7);
    size_t len = get32(response);
    assert(len >= 7 && len <= sizeof response);
    assert(response[4] == expected_type && get16(response + 5) == tag);
    assert(recv_exact(response + 7, len - 7) == len - 7);
    return len;
}

static size_t exchange(size_t req_len, uint8_t expected_type, uint16_t tag)
{
    return exchange_split(req_len, expected_type, tag, false);
}

static int try_connect(const char *path)
{
    struct sockaddr_un address;
    memset(&address, 0, sizeof address);
    address.sun_family = AF_UNIX;
    assert(strlen(path) < sizeof address.sun_path);
    memcpy(address.sun_path, path, strlen(path)); // zeroed: stays terminated
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    assert(fd >= 0);
    if (connect(fd, (const struct sockaddr *)&address, sizeof address) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int connect_server(const char *path)
{
    int fd = try_connect(path);
    assert(fd >= 0);
    return fd;
}

static void send_version(bool split)
{
    size_t pos = frame_begin(SF_P9_TVERSION, SF_P9_NOTAG);
    w32(&pos, 8192);
    wstr(&pos, "9P2000");
    size_t len = exchange_split(frame_end(pos), SF_P9_RVERSION,
                                SF_P9_NOTAG, split);
    assert(len == 7 + 4 + 2 + 6);
    assert(get32(response + 7) == 8192);
    assert(get16(response + 11) == 6 &&
           !memcmp(response + 13, "9P2000", 6));
}

static void attach_root(void)
{
    size_t pos = frame_begin(SF_P9_TATTACH, 1);
    w32(&pos, 1);
    w32(&pos, SF_P9_NOFID);
    wstr(&pos, "semfs");
    wstr(&pos, "");
    assert(exchange(frame_end(pos), SF_P9_RATTACH, 1) == 20);
}

static void walk_docs(void)
{
    size_t pos = frame_begin(SF_P9_TWALK, 2);
    w32(&pos, 1);
    w32(&pos, 2);
    w16(&pos, 1);
    wstr(&pos, "docs");
    assert(exchange(frame_end(pos), SF_P9_RWALK, 2) == 22);
}

static void open_read(void)
{
    size_t pos = frame_begin(SF_P9_TOPEN, 3);
    w32(&pos, 2);
    request[pos++] = 0;
    assert(exchange(frame_end(pos), SF_P9_ROPEN, 3) == 24);
}

static void read_docs(void)
{
    size_t pos = frame_begin(SF_P9_TREAD, 4);
    w32(&pos, 2);
    w64(&pos, 0);
    w32(&pos, 4096);
    size_t len = exchange(frame_end(pos), SF_P9_RREAD, 4);
    uint32_t count = get32(response + 7);
    assert(count == len - 11 && count >= 2);
    assert(response[11 + 8] == 0);
    assert(get16(response + 11 + 41) == 5 &&
           !memcmp(response + 11 + 43, "guide", 5));
}

static void write_readme(void)
{
    size_t pos = frame_begin(SF_P9_TWALK, 5);
    w32(&pos, 1);
    w32(&pos, 3);
    w16(&pos, 2);
    wstr(&pos, "docs");
    wstr(&pos, "readme");
    assert(exchange(frame_end(pos), SF_P9_RWALK, 5) == 35);
    pos = frame_begin(SF_P9_TOPEN, 6);
    w32(&pos, 3);
    request[pos++] = 1;
    assert(exchange(frame_end(pos), SF_P9_ROPEN, 6) == 24);
    pos = frame_begin(SF_P9_TWRITE, 7);
    w32(&pos, 3);
    w64(&pos, 0);
    w32(&pos, 7);
    memcpy(request + pos, "updated", 7);
    pos += 7;
    size_t len = exchange(frame_end(pos), SF_P9_RWRITE, 7);
    assert(len == 11 && get32(response + 7) == 7);
}

static void create_remove(void)
{
    size_t pos = frame_begin(SF_P9_TWSTAT, 8);
    w32(&pos, 1);
    assert(exchange(frame_end(pos), SF_P9_RERROR, 8) > 7);
    pos = frame_begin(SF_P9_TCREATE, 9);
    w32(&pos, 1);
    wstr(&pos, "x");
    w32(&pos, 0644);
    request[pos++] = 0;
    assert(exchange(frame_end(pos), SF_P9_RCREATE, 9) == 7 + 13 + 4);
    pos = frame_begin(SF_P9_TREMOVE, 9);
    w32(&pos, 1);
    assert(exchange(frame_end(pos), SF_P9_RREMOVE, 9) == 7);
}

// Walks fid 20 to names, sends a wstat that only renames, clunks fid 20.
static void rename_fid(const char **names, uint16_t count, const char *name,
                       bool ok)
{
    size_t pos = frame_begin(SF_P9_TWALK, 11);
    w32(&pos, 1);
    w32(&pos, 20);
    w16(&pos, count);
    for (uint16_t i = 0; i < count; i++)
        wstr(&pos, names[i]);
    assert(exchange(frame_end(pos), SF_P9_RWALK, 11) == 9 + 13u * count);
    pos = frame_begin(SF_P9_TWSTAT, 12);
    w32(&pos, 20);
    size_t n = pos;
    w16(&pos, 0);
    size_t start = pos;
    w16(&pos, 0);
    memset(request + pos, 0xff, 31 + 8); // keep type ... mtime and length
    pos += 31 + 8;
    wstr(&pos, name);
    wstr(&pos, "");
    wstr(&pos, "");
    wstr(&pos, "");
    put16(request + n, (uint16_t)(pos - start));
    put16(request + start, (uint16_t)(pos - start - 2));
    exchange(frame_end(pos), ok ? SF_P9_RWSTAT : SF_P9_RERROR, 12);
    pos = frame_begin(SF_P9_TCLUNK, 13);
    w32(&pos, 20);
    assert(exchange(frame_end(pos), SF_P9_RCLUNK, 13) == 7);
}

// Over the socket: replace an existing name, move to another directory by
// absolute name, refuse a name that climbs out.
static void renames(void)
{
    const char *guide[] = {"docs", "guide"}, *readme[] = {"docs", "readme"};
    const char *moved[] = {"moved"};
    attach_root(); // create_remove's Tremove clunked fid 1
    rename_fid(guide, 2, "readme", true);
    rename_fid(readme, 2, "/moved", true);
    rename_fid(moved, 1, "/../x", false);
    rename_fid(moved, 1, "/none/x", false);
}

static void version_msize(uint32_t msize, uint32_t expected)
{
    size_t pos = frame_begin(SF_P9_TVERSION, SF_P9_NOTAG);
    w32(&pos, msize);
    wstr(&pos, "9P2000");
    if (!expected) {
        assert(exchange(frame_end(pos), SF_P9_RERROR, SF_P9_NOTAG) > 7);
        return;
    }
    assert(exchange(frame_end(pos), SF_P9_RVERSION, SF_P9_NOTAG) == 19);
    assert(get32(response + 7) == expected);
}

static void attach_fid(uint32_t fid)
{
    size_t pos = frame_begin(SF_P9_TATTACH, 1);
    w32(&pos, fid);
    w32(&pos, SF_P9_NOFID);
    wstr(&pos, "semfs");
    wstr(&pos, "");
    assert(exchange(frame_end(pos), SF_P9_RATTACH, 1) == 20);
}

static bool clone_fid(uint32_t fid, uint32_t newfid)
{
    size_t pos = frame_begin(SF_P9_TWALK, 2);
    w32(&pos, fid);
    w32(&pos, newfid);
    w16(&pos, 0);
    send_all(request, frame_end(pos));
    assert(recv_exact(response, 7) == 7);
    size_t len = get32(response);
    assert(len >= 7 && recv_exact(response + 7, len - 7) == len - 7);
    return response[4] == SF_P9_RWALK && len == 9;
}

static size_t read_request(uint32_t fid, uint32_t count)
{
    size_t pos = frame_begin(SF_P9_TREAD, 4);
    w32(&pos, fid);
    w64(&pos, 0);
    w32(&pos, count);
    return frame_end(pos);
}

static uint8_t pattern(size_t i)
{
    return (uint8_t)(i * 7u + i / 251u);
}

// What real clients do at the edges: a fifth client while four are served,
// more fids than the table holds, msize far above or below the limits,
// a 60 KB reply larger than the socket buffer, a client that leaves before
// reading its reply, and pipelined requests.
static void test_limits(const char *sock_path)
{
    int slots[4];
    for (unsigned i = 0; i < 4; i++) {
        client_fd = slots[i] = connect_server(sock_path);
        send_version(false);
    }
    // The fifth connects (listen backlog) but is not served until one leaves.
#ifdef __CYGWIN__ // connect() there returns only once accepted: one leaves first
    close(slots[0]);
    slots[0] = -1;
#endif
    int fifth = client_fd = connect_server(sock_path);
    size_t pos = frame_begin(SF_P9_TVERSION, SF_P9_NOTAG);
    w32(&pos, 8192);
    wstr(&pos, "9P2000");
    send_all(request, frame_end(pos));
    struct pollfd wait = {fifth, POLLIN, 0};
    if (slots[0] >= 0) {
        assert(poll(&wait, 1, 300) == 0);
        close(slots[0]);
    }
    assert(poll(&wait, 1, 3000) == 1);
    assert(recv_exact(response, 19) == 19 && response[4] == SF_P9_RVERSION);
    for (unsigned i = 1; i < 4; i++)
        close(slots[i]);

    // 32 fids per session: the 33rd fails until one is clunked.
    attach_fid(1);
    for (uint32_t fid = 2; fid <= SF_P9_MAX_FIDS; fid++)
        assert(clone_fid(1, fid));
    assert(!clone_fid(1, SF_P9_MAX_FIDS + 1));
    pos = frame_begin(SF_P9_TCLUNK, 3);
    w32(&pos, 2);
    assert(exchange(frame_end(pos), SF_P9_RCLUNK, 3) == 7);
    assert(clone_fid(1, SF_P9_MAX_FIDS + 1));

    // msize is capped at 65536; below 256 the session is refused.
    version_msize(1000000, SF_P9_MAX_MSG);
    version_msize(255, 0);
    version_msize(SF_P9_MAX_MSG, SF_P9_MAX_MSG);
    attach_fid(1);
    pos = frame_begin(SF_P9_TCREATE, 5);
    w32(&pos, 1);
    wstr(&pos, "big");
    w32(&pos, 0644);
    request[pos++] = 2; // ORDWR
    assert(exchange(frame_end(pos), SF_P9_RCREATE, 5) == 24);
    const size_t big = 60000;
    pos = frame_begin(SF_P9_TWRITE, 6);
    w32(&pos, 1);
    w64(&pos, 0);
    w32(&pos, (uint32_t)big);
    for (size_t i = 0; i < big; i++)
        request[pos++] = pattern(i);
    assert(exchange(frame_end(pos), SF_P9_RWRITE, 6) == 11 &&
           get32(response + 7) == big);
    // The reply outgrows the socket buffer while nobody reads: the daemon
    // keeps the rest queued and serves other clients meanwhile.
    send_all(request, read_request(1, 65000));
    nanosleep(&(struct timespec){0, 100000000}, NULL);
    int other = connect_server(sock_path);
    int reader = client_fd;
    client_fd = other;
    send_version(false);
    close(other);
    client_fd = reader;
    assert(recv_exact(response, 11) == 11 && response[4] == SF_P9_RREAD &&
           get32(response) == 11 + big && get32(response + 7) == big);
    assert(recv_exact(response + 11, big) == big);
    for (size_t i = 0; i < big; i++)
        assert(response[11 + i] == pattern(i));
    // Gone before reading the reply: the send fails, the slot is freed.
    send_all(request, read_request(1, 65000));
    close(client_fd);

    // msize 256 caps every reply, and a larger request ends the session.
    client_fd = connect_server(sock_path);
    version_msize(256, 256);
    attach_fid(1);
    pos = frame_begin(SF_P9_TWALK, 7);
    w32(&pos, 1);
    w32(&pos, 2);
    w16(&pos, 1);
    wstr(&pos, "big");
    assert(exchange(frame_end(pos), SF_P9_RWALK, 7) == 22);
    pos = frame_begin(SF_P9_TOPEN, 8);
    w32(&pos, 2);
    request[pos++] = 0;
    assert(exchange(frame_end(pos), SF_P9_ROPEN, 8) == 24);
    assert(exchange(read_request(2, 8192), SF_P9_RREAD, 4) == 256);
    assert(get32(response + 7) == 256 - 11);
    for (size_t i = 0; i < 256 - 11; i++)
        assert(response[11 + i] == pattern(i));
    pos = frame_begin(SF_P9_TWRITE, 9);
    w32(&pos, 2);
    w64(&pos, 0);
    w32(&pos, 280);
    pos += 280;
    send_all(request, frame_end(pos));
    expect_closed(client_fd);
    close(client_fd);

    // Two requests in one write (kernel clients keep several in flight).
    client_fd = connect_server(sock_path);
    send_version(false);
    uint8_t both[18];
    for (unsigned i = 0; i < 2; i++) {
        pos = frame_begin(SF_P9_TFLUSH, (uint16_t)(21 + i));
        w16(&pos, 1);
        memcpy(both + 9 * i, request, frame_end(pos));
    }
    send_all(both, sizeof both);
    for (unsigned i = 0; i < 2; i++) {
        assert(recv_exact(response, 7) == 7 && get32(response) == 7);
        assert(response[4] == SF_P9_RFLUSH && get16(response + 5) == 21 + i);
    }
    close(client_fd);
}

#ifndef _WIN32
// A connect during listen must fail or queue, never harm the listener.
// NetBSD 11.1 panicked here within a second.
static void listen_while_connecting(const char *path)
{
    struct sockaddr_un address;
    memset(&address, 0, sizeof address);
    address.sun_family = AF_UNIX;
    memcpy(address.sun_path, path, strlen(path));
    pid_t pids[3];
    for (size_t i = 0; i < 3; i++) {
        pids[i] = fork();
        assert(pids[i] >= 0);
        if (!pids[i]) {
            alarm(60);
            for (;;) {
                int fd = socket(AF_UNIX, SOCK_STREAM, 0);
                (void)connect(fd, (const struct sockaddr *)&address,
                              sizeof address);
                close(fd);
            }
        }
    }
    for (unsigned round = 0; round < 300; round++) {
        int fd = sf_p9_listen(path);
#ifdef __CYGWIN__ // a removed name stays until the client reading it is done
        if (fd < 0) {
            nanosleep(&(struct timespec){0, 10000000}, NULL);
            fd = sf_p9_listen(path);
        }
#endif
        assert(fd >= 0);
        nanosleep(&(struct timespec){0, (long)(round % 20) * 100000}, NULL);
        assert(close(fd) == 0);
    }
    for (size_t i = 0; i < 3; i++) {
        assert(kill(pids[i], SIGKILL) == 0);
        assert(waitpid(pids[i], NULL, 0) == pids[i]);
    }
    assert(unlink(path) == 0);
}
#endif

int main(void)
{
    char wal_path[] = "/tmp/semfs-p9sock-XXXXXX";
    int fd = mkstemp(wal_path);
    assert(fd >= 0);
    assert(close(fd) == 0);
    assert(unlink(wal_path) == 0);
    char sock_path[] = "/tmp/semfs-p9sock-XXXXXX";
    fd = mkstemp(sock_path);
    assert(fd >= 0);
    assert(close(fd) == 0);
    assert(unlink(sock_path) == 0);

    SfWal wal;
    assert(sf_wal_open(&wal, wal_path, true, true));
    uint64_t seq = 0;
    assert(sf_wal_append(&wal, SF_WAL_PUT, "p/docs/readme", 13,
                         "hello", 5, &seq) && seq == 1);
    assert(sf_wal_append(&wal, SF_WAL_PUT, "p/docs/guide", 12,
                         "guide", 5, &seq) && seq == 2);
    assert(sf_wal_close(&wal));
    char long_path[200];
    memset(long_path, 'a', sizeof long_path - 1);
    long_path[sizeof long_path - 1] = 0;
    assert(sf_p9_listen(long_path) < 0);
    // Missing directory (bind fails) or a file where a directory should be.
    assert(sf_p9_listen("/nonexistent-semfs-dir/p9.sock") < 0);
    assert(sf_p9_listen("/etc/hosts/p9.sock") < 0);
    // A path that is not a socket is never replaced.
    fd = open(sock_path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    assert(fd >= 0 && close(fd) == 0);
    assert(sf_p9_listen(sock_path) < 0);
    assert(unlink(sock_path) == 0);
#ifndef _WIN32
    listen_while_connecting(sock_path);
#endif

#ifdef _WIN32
    char *args[] = {"semfsd", "--wal", wal_path, "--socket", sock_path, NULL};
    pid_t pid = os_spawn("./semfsd", args, -1, -1, -1);
    assert(pid >= 0);
#else
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        alarm(60); // an aborted test leaves no orphan daemon
        execl("./semfsd", "semfsd", "--wal", wal_path, "--socket", sock_path,
              (char *)NULL);
        _exit(127);
    }
#endif
    for (int tries = 0; (client_fd = try_connect(sock_path)) < 0; tries++) {
        assert(tries < 500);
        struct timespec pause = {0, 10000000};
        nanosleep(&pause, NULL);
    }
    struct stat st;
    assert(stat(sock_path, &st) == 0 && (st.st_mode & 0777) == 0600);
    send_version(true);
    attach_root();
    walk_docs();
    open_read();
    read_docs();
    write_readme();
    create_remove();
    renames();
    size_t pos = frame_begin(SF_P9_TFLUSH, 10);
    w16(&pos, 4);
    assert(exchange(frame_end(pos), SF_P9_RFLUSH, 10) == 7);
    close(client_fd);

    client_fd = connect_server(sock_path);
    uint8_t bad[7] = {3, 0, 0, 0, SF_P9_TVERSION, 0, 0};
    send_all(bad, sizeof bad);
    expect_closed(client_fd);
    close(client_fd);

    client_fd = connect_server(sock_path);
    uint8_t huge[7] = {0, 0, 2, 0, SF_P9_TVERSION, 0, 0};
    put32(huge, SF_P9_MAX_MSG + 1);
    send_all(huge, sizeof huge);
    expect_closed(client_fd);
    close(client_fd);

    client_fd = connect_server(sock_path);
    uint8_t partial[9] = {20, 0, 0, 0, SF_P9_TVERSION, 0, 0, 0, 0};
    send_all(partial, sizeof partial);
    close(client_fd);

    test_limits(sock_path);

    // The daemon outlived every bad client; it still answers.
    client_fd = connect_server(sock_path);
    send_version(false);
    close(client_fd);
    int status = 0;
    assert(kill(pid, SIGTERM) == 0 && waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    assert(sf_wal_open(&wal, wal_path, false, false));
    assert(sf_index_load(&index_state, &wal));
    const uint8_t *value = NULL;
    size_t value_len = 0;
    assert(sf_index_lookup(&index_state, "/moved", &value, &value_len));
    assert(value_len == 5 && !memcmp(value, "guide", 5));
    bool is_dir = false;
    assert(!sf_index_exists(&index_state, "/docs/readme", &is_dir) &&
           !sf_index_exists(&index_state, "/docs/guide", &is_dir));
    assert(sf_wal_close(&wal));
    assert(unlink(wal_path) == 0);
    puts("p9 server tests passed");
    return 0;
}
