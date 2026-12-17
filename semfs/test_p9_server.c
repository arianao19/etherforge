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
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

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
    // A path that is not a socket is never replaced.
    fd = open(sock_path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    assert(fd >= 0 && close(fd) == 0);
    assert(sf_p9_listen(sock_path) < 0);
    assert(unlink(sock_path) == 0);

    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        alarm(60); // an aborted test leaves no orphan daemon
        execl("./semfsd", "semfsd", "--wal", wal_path, "--socket", sock_path,
              (char *)NULL);
        _exit(127);
    }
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
    assert(sf_index_lookup(&index_state, "/docs/readme", &value, &value_len));
    assert(value_len == 7 && !memcmp(value, "updated", 7));
    assert(sf_wal_close(&wal));
    assert(unlink(wal_path) == 0);
    puts("p9 server tests passed");
    return 0;
}
