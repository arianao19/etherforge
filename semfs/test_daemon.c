#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700 // glibc < 2.12 shows pread/mkstemp only with XSI
#include "index.h"
#include "p9.h"
#include "wal.h"

#include <arpa/inet.h>
#undef NDEBUG // checks have side effects: never compile them out
#include <assert.h>
#include <errno.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "monotime.h"

static uint8_t request[SF_P9_MAX_MSG];
static uint8_t response[SF_P9_MAX_MSG];

static void sleep_ms(unsigned ms)
{
    struct timespec pause = {(time_t)(ms / 1000),
                             (long)((ms % 1000) * 1000000)};
    nanosleep(&pause, NULL);
}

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

static void send_all(int fd, const uint8_t *data, size_t len)
{
    size_t used = 0;
    while (used < len) {
        ssize_t n = send(fd, data + used, len - used, 0);
        assert(n > 0);
        used += (size_t)n;
    }
}

static size_t recv_exact(int fd, uint8_t *data, size_t len)
{
    size_t used = 0;
    while (used < len) {
        ssize_t n = recv(fd, data + used, len - used, 0);
        if (n <= 0)
            break;
        used += (size_t)n;
    }
    return used;
}

static size_t roundtrip(int fd, size_t req_len)
{
    send_all(fd, request, req_len);
    assert(recv_exact(fd, response, 7) == 7);
    size_t len = get32(response);
    assert(len >= 7 && len <= sizeof response);
    assert(recv_exact(fd, response + 7, len - 7) == len - 7);
    return len;
}

static size_t exchange(int fd, size_t req_len, uint8_t type, uint16_t tag)
{
    size_t len = roundtrip(fd, req_len);
    assert(response[4] == type && get16(response + 5) == tag);
    return len;
}

static int connect_once(const char *path)
{
    struct sockaddr_un address;
    memset(&address, 0, sizeof address);
    address.sun_family = AF_UNIX;
    assert(strlen(path) < sizeof address.sun_path);
    memcpy(address.sun_path, path, strlen(path)); // zeroed: stays terminated
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    if (connect(fd, (const struct sockaddr *)&address,
                sizeof address) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int connect_retry(const char *path)
{
    for (unsigned i = 0; i < 500; i++) {
        int fd = connect_once(path);
        if (fd >= 0)
            return fd;
        sleep_ms(10);
    }
    assert(0);
    return -1;
}

static void client_version(int fd)
{
    size_t pos = frame_begin(SF_P9_TVERSION, SF_P9_NOTAG);
    w32(&pos, 8192);
    wstr(&pos, "9P2000");
    size_t len = exchange(fd, frame_end(pos), SF_P9_RVERSION, SF_P9_NOTAG);
    assert(get32(response + 7) == 8192 && len == 19);
}

static void client_attach(int fd, uint32_t fid)
{
    size_t pos = frame_begin(SF_P9_TATTACH, 1);
    w32(&pos, fid);
    w32(&pos, SF_P9_NOFID);
    wstr(&pos, "semfs");
    wstr(&pos, "");
    assert(exchange(fd, frame_end(pos), SF_P9_RATTACH, 1) == 20);
}

static bool client_walk(int fd, uint32_t fid, uint32_t newfid,
                        const char *name, uint8_t type, uint16_t tag)
{
    size_t pos = frame_begin(SF_P9_TWALK, tag);
    w32(&pos, fid);
    w32(&pos, newfid);
    w16(&pos, 1);
    wstr(&pos, name);
    size_t len = roundtrip(fd, frame_end(pos));
    if (response[4] != SF_P9_RWALK || get16(response + 5) != tag ||
        get16(response + 7) != 1 || len != 22 || response[9] != type)
        return false;
    return true;
}

static bool client_open(int fd, uint32_t fid, uint8_t mode, uint16_t tag)
{
    size_t pos = frame_begin(SF_P9_TOPEN, tag);
    w32(&pos, fid);
    request[pos++] = mode;
    size_t len = roundtrip(fd, frame_end(pos));
    return response[4] == SF_P9_ROPEN && get16(response + 5) == tag &&
           len == 24;
}

static bool client_read(int fd, uint32_t fid, uint32_t count,
                        const uint8_t **data, size_t *len_out, uint16_t tag)
{
    size_t pos = frame_begin(SF_P9_TREAD, tag);
    w32(&pos, fid);
    w64(&pos, 0);
    w32(&pos, count);
    size_t len = roundtrip(fd, frame_end(pos));
    if (response[4] != SF_P9_RREAD || get16(response + 5) != tag)
        return false;
    size_t n = get32(response + 7);
    if (n != len - 11)
        return false;
    *data = response + 11;
    *len_out = n;
    return true;
}

// False on Rerror (e.g. a fresh node still catching up refuses writes).
static bool client_try_write(int fd, uint32_t fid, const char *text,
                             uint16_t tag)
{
    size_t len = strlen(text);
    size_t pos = frame_begin(SF_P9_TWRITE, tag);
    w32(&pos, fid);
    w64(&pos, 0);
    w32(&pos, (uint32_t)len);
    memcpy(request + pos, text, len);
    pos += len;
    size_t out = roundtrip(fd, frame_end(pos));
    if (response[4] != SF_P9_RWRITE)
        return false;
    assert(get16(response + 5) == tag && out == 11 &&
           get32(response + 7) == len);
    return true;
}

static void client_write(int fd, uint32_t fid, const char *text, uint16_t tag)
{
    assert(client_try_write(fd, fid, text, tag));
}

static int bind_tcp(uint16_t port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0), on = 1;
    struct sockaddr_in address;
    memset(&address, 0, sizeof address);
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(UINT32_C(0x7f000001));
    address.sin_port = htons(port);
    // Like semfsd: a TIME_WAIT left by an earlier catch-up must not block it.
    if (fd >= 0 &&
        (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on) != 0 ||
         bind(fd, (const struct sockaddr *)&address, sizeof address) != 0)) {
        close(fd);
        fd = -1;
    }
    return fd;
}

// Free for UDP sync and for TCP catch-up, which uses the same number.
static uint16_t free_port(void)
{
    for (;;) {
        int fd = socket(AF_INET, SOCK_DGRAM, 0);
        assert(fd >= 0);
        struct sockaddr_in address;
        memset(&address, 0, sizeof address);
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(UINT32_C(0x7f000001));
        address.sin_port = 0;
        assert(bind(fd, (const struct sockaddr *)&address,
                    sizeof address) == 0);
        socklen_t len = sizeof address;
        assert(getsockname(fd, (struct sockaddr *)&address, &len) == 0);
        uint16_t port = ntohs(address.sin_port);
        int tcp = bind_tcp(port);
        close(fd);
        if (tcp >= 0) {
            close(tcp);
            return port;
        }
    }
}

static const char *peer_host = "127.0.0.1";

// Exercise the IPv6 path where the host has a v6 loopback.
static bool have_ipv6_loopback(void)
{
    int fd = socket(AF_INET6, SOCK_DGRAM, 0);
    if (fd < 0)
        return false;
    struct sockaddr_in6 address;
    memset(&address, 0, sizeof address);
    address.sin6_family = AF_INET6;
    address.sin6_addr = in6addr_loopback;
    bool ok = bind(fd, (const struct sockaddr *)&address, sizeof address) == 0;
    close(fd);
    return ok;
}

static const char *sync_key; // --sync-key for spawned daemons when set

static pid_t spawn_daemon(const char *wal, const char *sock,
                          uint16_t port, uint16_t peer_port,
                          uint32_t session, uint32_t peer_session)
{
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        char port_text[16], peer_text[40], session_text[16];
        char peer_session_text[16];
        snprintf(port_text, sizeof port_text, "%u", port);
        snprintf(peer_text, sizeof peer_text, "%s:%u", peer_host, peer_port);
        snprintf(session_text, sizeof session_text, "%u", session);
        snprintf(peer_session_text, sizeof peer_session_text, "%u",
                 peer_session);
        char *args[] = {"semfsd", "--wal", (char *)wal, "--socket",
                        (char *)sock, "--sync-port", port_text,
                        "--sync-peer", peer_text, "--sync-session",
                        session_text, "--sync-peer-session",
                        peer_session_text, "--sync-key", (char *)sync_key,
                        NULL};
        if (!sync_key)
            args[13] = NULL;
        alarm(300); // survives execv: an aborted test leaves no orphan daemon
        execv("./semfsd", args);
        _exit(127);
    }
    return pid;
}

static bool contains_text(const uint8_t *data, size_t len, const char *needle)
{
    size_t needle_len = strlen(needle);
    if (needle_len > len)
        return false;
    for (size_t i = 0; i + needle_len <= len; i++)
        if (!memcmp(data + i, needle, needle_len))
            return true;
    return false;
}

static bool client_walk_parts(int fd, uint32_t fid, uint32_t newfid,
                              const char **names, size_t count, uint16_t tag)
{
    size_t pos = frame_begin(SF_P9_TWALK, tag);
    w32(&pos, fid);
    w32(&pos, newfid);
    w16(&pos, (uint16_t)count);
    for (size_t i = 0; i < count; i++)
        wstr(&pos, names[i]);
    size_t len = roundtrip(fd, frame_end(pos));
    if (response[4] != SF_P9_RWALK || get16(response + 5) != tag ||
        get16(response + 7) != count || len != 7 + 2 + 13 * count)
        return false;
    // Every step a directory except the last, which is the file.
    for (size_t i = 0; i < count; i++)
        if (response[9 + 13 * i] != (i + 1 < count ? 0x80 : 0))
            return false;
    return true;
}

static bool read_trace_path(const char *sock, const char *run,
                            const char *needle)
{
    int fd = connect_once(sock);
    if (fd < 0)
        return false;
    size_t pos = frame_begin(SF_P9_TVERSION, SF_P9_NOTAG);
    w32(&pos, 8192);
    wstr(&pos, "9P2000");
    roundtrip(fd, frame_end(pos));
    if (response[4] != SF_P9_RVERSION) {
        close(fd);
        return false;
    }
    pos = frame_begin(SF_P9_TATTACH, 1);
    w32(&pos, 1);
    w32(&pos, SF_P9_NOFID);
    wstr(&pos, "semfs");
    wstr(&pos, "");
    roundtrip(fd, frame_end(pos));
    if (response[4] != SF_P9_RATTACH) {
        close(fd);
        return false;
    }
    const char *names[2] = {"chrono", run};
    if (!client_walk_parts(fd, 1, 2, names, 2, 2) ||
        !client_open(fd, 2, 0, 3)) {
        close(fd);
        return false;
    }
    const uint8_t *data = NULL;
    size_t data_len = 0;
    bool match = client_read(fd, 2, 1024, &data, &data_len, 4) &&
                 contains_text(data, data_len, needle);
    close(fd);
    return match;
}

static bool value_contains(const SfIndex *index, const char *path,
                           const char *needle)
{
    const uint8_t *value = NULL;
    size_t value_len = 0;
    return sf_index_lookup(index, path, &value, &value_len) &&
           contains_text(value, value_len, needle);
}

static void run_chrono_trace(const char *chrono_path, const char *wal_path,
                             uint32_t *trace_pid)
{
    int pipe_fd[2];
    assert(pipe(pipe_fd) == 0);
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        close(pipe_fd[0]);
        assert(dup2(pipe_fd[1], STDOUT_FILENO) >= 0);
        close(pipe_fd[1]);
        execl(chrono_path, chrono_path, "run", "--wal", wal_path, "--",
              "/bin/sh", "-c", "exit 0", (char *)NULL);
        _exit(127);
    }
    close(pipe_fd[1]);
    char output[1024];
    size_t total = 0;
    while (total < sizeof output - 1) {
        ssize_t got = read(pipe_fd[0], output + total,
                           sizeof output - 1 - total);
        if (got <= 0)
            break;
        total += (size_t)got;
    }
    close(pipe_fd[0]);
    output[total] = 0;
    int status = 0;
    assert(waitpid(child, &status, 0) == child);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    const char *marker = strstr(output, "kind=START pid=");
    assert(marker);
    marker += strlen("kind=START pid=");
    unsigned long parsed = strtoul(marker, NULL, 10);
    assert(parsed > 0 && parsed <= UINT32_MAX);
    *trace_pid = (uint32_t)parsed;
}

static void test_trace_sync(const char *chrono_path)
{
    char wal_a[] = "/tmp/semfsd-trace-a-XXXXXX";
    char wal_b[] = "/tmp/semfsd-trace-b-XXXXXX";
    char sock_a[] = "/tmp/semfsd-trace-a-XXXXXX.sock";
    char sock_b[] = "/tmp/semfsd-trace-b-XXXXXX.sock";
    int fd = mkstemp(wal_a);
    assert(fd >= 0);
    assert(close(fd) == 0);
    assert(unlink(wal_a) == 0);
    fd = mkstemp(wal_b);
    assert(fd >= 0);
    assert(close(fd) == 0);
    assert(unlink(wal_b) == 0);
    unlink(sock_a);
    unlink(sock_b);

    // This pair syncs encrypted + authenticated; a world-readable key is refused.
    char key_path[] = "/tmp/semfsd-key-XXXXXX";
    int key_fd = mkstemp(key_path);
    assert(key_fd >= 0);
    uint8_t key[32];
    for (unsigned i = 0; i < sizeof key; i++)
        key[i] = (uint8_t)(i * 37 + 11);
    assert(write(key_fd, key, sizeof key) == (ssize_t)sizeof key);
    assert(close(key_fd) == 0);
    sync_key = key_path;
    assert(chmod(key_path, 0644) == 0);
    pid_t refused = spawn_daemon(wal_b, sock_b, 1, 2, 302, 301);
    int refused_status = 0;
    assert(waitpid(refused, &refused_status, 0) == refused);
    assert(WIFEXITED(refused_status) && WEXITSTATUS(refused_status) == 1);
    assert(chmod(key_path, 0600) == 0);

    uint32_t trace_pid = 0;
    run_chrono_trace(chrono_path, wal_a, &trace_pid);
    // The run's file name (<unix start>-<pid>) is known only from the WAL.
    char run[64];
    {
        SfWal wal;
        static SfIndex index;
        SfIndexEntry runs[2];
        size_t count = 0;
        assert(sf_wal_open(&wal, wal_a, false, false) &&
               sf_index_load(&index, &wal));
        assert(sf_index_list(&index, "/chrono", runs, 2, &count) && count == 1);
        snprintf(run, sizeof run, "%.*s", (int)runs[0].name_len, runs[0].name);
        assert(sf_wal_close(&wal));
    }
    uint16_t port_a = free_port(), port_b = free_port();
    while (port_b == port_a)
        port_b = free_port();
    pid_t pid_b = spawn_daemon(wal_b, sock_b, port_b, port_a, 302, 301);
    int ready = connect_retry(sock_b);
    close(ready);
    pid_t pid_a = spawn_daemon(wal_a, sock_a, port_a, port_b, 301, 302);

    bool synced = false;
    for (unsigned attempt = 0; attempt < 400; attempt++) {
        if (read_trace_path(sock_b, run, "kind=START") &&
            read_trace_path(sock_b, run, "kind=EXIT") &&
            read_trace_path(sock_b, run, "kind=RESOURCE")) {
            synced = true;
            break;
        }
        sleep_ms(10);
    }
    assert(synced);
    // semfsd A holds its WAL; a concurrent chrono writer must fail closed.
    pid_t locked = fork();
    assert(locked >= 0);
    if (!locked) {
        if (!freopen("/dev/null", "w", stdout) ||
            !freopen("/dev/null", "w", stderr))
            _exit(127);
        execl(chrono_path, chrono_path, "run", "--wal", wal_a, "--",
              "/bin/sh", "-c", "exit 0", (char *)NULL);
        _exit(127);
    }
    int locked_status = 0;
    assert(waitpid(locked, &locked_status, 0) == locked);
    assert(WIFEXITED(locked_status) && WEXITSTATUS(locked_status) != 0 &&
           WEXITSTATUS(locked_status) != 127);
    assert(kill(pid_a, SIGTERM) == 0);
    assert(kill(pid_b, SIGINT) == 0);
    int status_a = 0, status_b = 0;
    assert(waitpid(pid_a, &status_a, 0) == pid_a);
    assert(waitpid(pid_b, &status_b, 0) == pid_b);
    assert(WIFEXITED(status_a) && WEXITSTATUS(status_a) == 0);
    assert(WIFEXITED(status_b) && WEXITSTATUS(status_b) == 0);
    sync_key = NULL;
    assert(unlink(key_path) == 0);

    SfWal wal;
    static SfIndex index;
    const char *paths[2] = {wal_a, wal_b};
    for (unsigned i = 0; i < 2; i++) {
        // Both sides saw each other's first epoch; b ran once before (refused run
        // stops before the epoch file), so each own epoch is 1.
        // Line 0: own epoch; line 1: the peer's session and its epoch.
        char epoch_path[64], text[64] = {0}, expect[64];
        snprintf(epoch_path, sizeof epoch_path, "%s.epoch", paths[i]);
        snprintf(expect, sizeof expect,
                 "0000000001 0000000000\n%010u 0000000001\n", i ? 301 : 302);
        FILE *file = fopen(epoch_path, "r");
        assert(file && fread(text, 1, sizeof text - 1, file) == 44);
        assert(!strcmp(text, expect));
        fclose(file);
        assert(unlink(epoch_path) == 0);
    }
    for (unsigned i = 0; i < 2; i++) {
        assert(sf_wal_open(&wal, paths[i], false, false));
        assert(sf_index_load(&index, &wal));
        // One file per run: /chrono/<unix start>-<pid>, one line per event.
        SfIndexEntry runs[4];
        size_t count = 0;
        char suffix[16], path[64];
        snprintf(suffix, sizeof suffix, "-%u", trace_pid);
        assert(sf_index_list(&index, "/chrono", runs, 4, &count) &&
               count == 1 && runs[0].name_len > strlen(suffix) &&
               !memcmp(runs[0].name + runs[0].name_len - strlen(suffix), suffix,
                       strlen(suffix)));
        snprintf(path, sizeof path, "/chrono/%.*s", (int)runs[0].name_len,
                 runs[0].name);
        assert(value_contains(&index, path, "kind=START"));
        assert(value_contains(&index, path, "kind=EXIT"));
        assert(value_contains(&index, path, "kind=RESOURCE"));
        assert(sf_wal_close(&wal));
        assert(unlink(paths[i]) == 0);
    }
}

static bool read_named(const char *sock, const char *name,
                       const char *expected, size_t expected_len)
{
    int fd = connect_once(sock);
    if (fd < 0)
        return false;
    size_t pos = frame_begin(SF_P9_TVERSION, SF_P9_NOTAG);
    w32(&pos, 8192);
    wstr(&pos, "9P2000");
    size_t len = roundtrip(fd, frame_end(pos));
    if (response[4] != SF_P9_RVERSION) {
        close(fd);
        return false;
    }
    (void)len;
    pos = frame_begin(SF_P9_TATTACH, 1);
    w32(&pos, 1);
    w32(&pos, SF_P9_NOFID);
    wstr(&pos, "semfs");
    wstr(&pos, "");
    len = roundtrip(fd, frame_end(pos));
    if (response[4] != SF_P9_RATTACH) {
        close(fd);
        return false;
    }
    (void)len;
    if (!client_walk(fd, 1, 2, name, 0, 2) ||
        !client_open(fd, 2, 0, 3)) {
        close(fd);
        return false;
    }
    const uint8_t *data = NULL;
    size_t data_len = 0;
    bool match = false;
    if (client_read(fd, 2, 32, &data, &data_len, 4))
        match = data_len == expected_len &&
                !memcmp(data, expected, expected_len);
    close(fd);
    return match;
}

// A node that wrote while apart: its own origin, stamped records.
static void write_apart(const char *path, uint32_t origin, const char *names)
{
    SfWal wal;
    static SfIndex index;
    assert(sf_wal_open(&wal, path, true, true));
    SfStamp ident = {origin, 0, 0};
    assert(sf_wal_append_stamped(&wal, &ident, SF_WAL_IDENT, NULL, 0, NULL, 0,
                                 NULL));
    assert(sf_index_load(&index, &wal));
    assert(sf_index_write(&index, &wal, "/x", 0, "1", 1, NULL));
    for (const char *n = names; *n; n++) {
        char path_name[3] = {'/', *n, 0};
        char value = (char)(*n - 'a' + 'A');
        assert(sf_index_write(&index, &wal, path_name, 0, &value, 1, NULL));
    }
    assert(sf_wal_close(&wal));
}

// Both nodes wrote while apart (same seqs, different records); on contact
// they merge by dot and last-writer-wins, no rebase, and agree on all keys.
static void test_conflict_converges(void)
{
    char wal_a[] = "/tmp/semfsd-ca-XXXXXX";
    char wal_b[] = "/tmp/semfsd-cb-XXXXXX";
    char sock_a[] = "/tmp/semfsd-ca-XXXXXX.sock";
    char sock_b[] = "/tmp/semfsd-cb-XXXXXX.sock";
    int fd = mkstemp(wal_a);
    assert(fd >= 0 && close(fd) == 0 && unlink(wal_a) == 0);
    fd = mkstemp(wal_b);
    assert(fd >= 0 && close(fd) == 0 && unlink(wal_b) == 0);
    unlink(sock_a);
    unlink(sock_b);
    write_apart(wal_a, 7001, "a");
    write_apart(wal_b, 7002, "bc");

    uint16_t port_a = free_port(), port_b = free_port();
    while (port_b == port_a)
        port_b = free_port();
    if (have_ipv6_loopback())
        peer_host = "[::1]";
    pid_t pid_a = spawn_daemon(wal_a, sock_a, port_a, port_b, 401, 402);
    pid_t pid_b = spawn_daemon(wal_b, sock_b, port_b, port_a, 402, 401);
    const char *socks[2] = {sock_a, sock_b};
    bool converged = false;
    for (unsigned attempt = 0; attempt < 500 && !converged; attempt++) {
        converged = true;
        for (unsigned i = 0; i < 2; i++)
            converged = converged && read_named(socks[i], "a", "A", 1) &&
                        read_named(socks[i], "b", "B", 1) &&
                        read_named(socks[i], "c", "C", 1);
        if (!converged)
            sleep_ms(10);
    }
    assert(converged);
    assert(kill(pid_a, SIGTERM) == 0 && kill(pid_b, SIGTERM) == 0);
    int status = 0;
    assert(waitpid(pid_a, &status, 0) == pid_a && WIFEXITED(status) &&
           WEXITSTATUS(status) == 0);
    assert(waitpid(pid_b, &status, 0) == pid_b && WIFEXITED(status) &&
           WEXITSTATUS(status) == 0);

    // Same version vector and the same live state on both sides.
    static SfIndex ia, ib;
    SfWal wa, wb;
    assert(sf_wal_open(&wa, wal_a, false, false));
    assert(sf_wal_open(&wb, wal_b, false, false));
    assert(sf_index_load(&ia, &wa) && sf_index_load(&ib, &wb));
    assert(sf_index_vv(&ia, 7001) == 2 && sf_index_vv(&ib, 7001) == 2);
    assert(sf_index_vv(&ia, 7002) == 3 && sf_index_vv(&ib, 7002) == 3);
    const char *names[] = {"/x", "/a", "/b", "/c"};
    for (unsigned i = 0; i < 4; i++) {
        const uint8_t *va = NULL, *vb = NULL;
        size_t la = 0, lb = 0;
        assert(sf_index_lookup(&ia, names[i], &va, &la) &&
               sf_index_lookup(&ib, names[i], &vb, &lb) && la == lb &&
               !memcmp(va, vb, la));
    }
    assert(sf_wal_close(&wa) && sf_wal_close(&wb));
    assert(unlink(wal_a) == 0 && unlink(wal_b) == 0);
    peer_host = "127.0.0.1";
}

// Daemon with any number of peers (ports[i] with session ids[i]).
static pid_t spawn_peers(const char *wal, const char *sock, uint16_t port,
                         uint32_t session, const uint16_t *ports,
                         const uint32_t *ids, unsigned count)
{
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid)
        return pid;
    static char text[16][48];
    char *args[32];
    unsigned n = 0, t = 0;
    args[n++] = "semfsd";
    args[n++] = "--wal";
    args[n++] = (char *)wal;
    args[n++] = "--socket";
    args[n++] = (char *)sock;
    snprintf(text[t], sizeof text[t], "%u", port);
    args[n++] = "--sync-port";
    args[n++] = text[t++];
    snprintf(text[t], sizeof text[t], "%u", session);
    args[n++] = "--sync-session";
    args[n++] = text[t++];
    for (unsigned i = 0; i < count; i++) {
        snprintf(text[t], sizeof text[t], "127.0.0.1:%u", ports[i]);
        args[n++] = "--sync-peer";
        args[n++] = text[t++];
        snprintf(text[t], sizeof text[t], "%u", ids[i]);
        args[n++] = "--sync-peer-session";
        args[n++] = text[t++];
    }
    args[n] = NULL;
    alarm(300); // survives execv: an aborted test leaves no orphan daemon
    execv("./semfsd", args);
    _exit(127);
}

static bool wait_named(const char *sock, const char *name, const char *text)
{
    for (unsigned attempt = 0; attempt < 1000; attempt++) {
        if (read_named(sock, name, text, strlen(text)))
            return true;
        sleep_ms(10);
    }
    return false;
}

static void write_named(const char *sock, const char *name, const char *text)
{
    int fd = connect_retry(sock);
    client_version(fd);
    client_attach(fd, 1);
    // Create if missing, then write: fresh nodes may refuse until caught up.
    bool open = false;
    for (unsigned attempt = 0; attempt < 1000; attempt++) {
        if (!open)
            open = client_walk(fd, 1, 2, name, 0, 2) && client_open(fd, 2, 1, 3);
        if (open && client_try_write(fd, 2, text, 4)) {
            close(fd);
            return;
        }
        sleep_ms(10);
    }
    assert(!"write_named: file never appeared");
}

static void stop_daemon(pid_t pid)
{
    int status = 0;
    assert(kill(pid, SIGTERM) == 0);
    assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) &&
           WEXITSTATUS(status) == 0);
}

// Chain a - b - c: a and c never talk, so every record relays through b.
// A peer more than 1000 records behind gets them over TCP. With TCP held by
// a listener that never answers, wirebus alone must still get it there.
// Returns the seconds from start to the last record merged.
static double catch_up(const char *key_path, bool block_tcp)
{
    char wal_a[] = "/tmp/semfsd-ua-XXXXXX";
    char wal_b[] = "/tmp/semfsd-ub-XXXXXX";
    char sock_a[] = "/tmp/semfsd-ua-XXXXXX.sock";
    char sock_b[] = "/tmp/semfsd-ub-XXXXXX.sock";
    int fd = mkstemp(wal_a);
    assert(fd >= 0 && close(fd) == 0 && unlink(wal_a) == 0);
    fd = mkstemp(wal_b);
    assert(fd >= 0 && close(fd) == 0 && unlink(wal_b) == 0);
    unlink(sock_a);
    unlink(sock_b);
    static SfIndex ia, ib;
    SfWal wa, wb;
    assert(sf_wal_open(&wa, wal_a, true, true) && sf_index_load(&ia, &wa) &&
           sf_index_ensure_self(&ia, &wa));
    uint32_t origin = ia.self;
    uint8_t value[200];
    char key[16];
    for (unsigned i = 0; i < 3000; i++) { // commit: no fsync per record
        int n = snprintf(key, sizeof key, "p/n%u", i % 50);
        memset(value, (int)(i & 0xff), sizeof value);
        assert(sf_index_commit(&ia, &wa, SF_WAL_PUT, (const uint8_t *)key,
                               (size_t)n, value, sizeof value, NULL));
    }
    assert(sf_index_write(&ia, &wa, "/done", 0, "Y", 1, NULL)); // syncs
    assert(sf_wal_close(&wa));

    uint16_t port_a = free_port(), port_b = free_port();
    while (port_b == port_a)
        port_b = free_port();
    int blocker = -1;
    if (block_tcp) { // accepts nothing: the hello is never answered
        blocker = bind_tcp(port_b);
        assert(blocker >= 0 && listen(blocker, 4) == 0);
    }
    sync_key = key_path;
    pid_t pid_b = spawn_daemon(wal_b, sock_b, port_b, port_a, 502, 501);
    close(connect_retry(sock_b));
    uint64_t start = wb_monotonic_ns();
    pid_t pid_a = spawn_daemon(wal_a, sock_a, port_a, port_b, 501, 502);
    bool done = false;
    for (unsigned attempt = 0; attempt < 6000 && !done; attempt++) {
        done = read_named(sock_b, "done", "Y", 1);
        if (!done)
            sleep_ms(5);
    }
    double seconds = (double)(wb_monotonic_ns() - start) / 1e9;
    assert(done);
    stop_daemon(pid_a);
    stop_daemon(pid_b);
    if (blocker >= 0)
        close(blocker);
    sync_key = NULL;

    // Every record of A, in order, and the same value for every key.
    assert(sf_wal_open(&wa, wal_a, false, false) &&
           sf_wal_open(&wb, wal_b, false, false));
    assert(sf_index_load(&ia, &wa) && sf_index_load(&ib, &wb));
    assert(sf_index_vv(&ib, origin) == 3001 &&
           sf_index_vv(&ia, origin) == 3001);
    for (unsigned i = 0; i < 50; i++) {
        const uint8_t *va = NULL, *vb = NULL;
        size_t la = 0, lb = 0;
        snprintf(key, sizeof key, "/n%u", i);
        assert(sf_index_lookup(&ia, key, &va, &la) &&
               sf_index_lookup(&ib, key, &vb, &lb) && la == lb &&
               la == sizeof value && !memcmp(va, vb, la));
    }
    assert(sf_wal_close(&wa) && sf_wal_close(&wb));
    assert(unlink(wal_a) == 0 && unlink(wal_b) == 0);
    if (key_path) { // --sync-key keeps the nonce epoch next to the WAL
        char epoch[sizeof wal_a + 6];
        snprintf(epoch, sizeof epoch, "%s.epoch", wal_a);
        assert(unlink(epoch) == 0);
        snprintf(epoch, sizeof epoch, "%s.epoch", wal_b);
        assert(unlink(epoch) == 0);
    }
    return seconds;
}

static void test_catch_up(void)
{
    char key_path[] = "/tmp/semfsd-ukey-XXXXXX";
    int fd = mkstemp(key_path);
    assert(fd >= 0);
    uint8_t key[32];
    for (unsigned i = 0; i < sizeof key; i++)
        key[i] = (uint8_t)(i * 53 + 5);
    assert(write(fd, key, sizeof key) == (ssize_t)sizeof key &&
           close(fd) == 0);
    double udp = catch_up(key_path, true);
    double tcp = catch_up(key_path, false);
    // wirebus is paced: 3000 records of ~250 B fill 1000 payloads of 2.5 ms
    // slots, 2.5 s on any machine. TCP only needs the CPU.
    printf("catch-up of 3000 records: tcp %.2f s, udp only %.2f s\n", tcp, udp);
    assert(udp > 1.5 && tcp < udp / 2);
    assert(unlink(key_path) == 0);
}

static void test_three_node_chain(void)
{
    char wal[3][32], sock[3][sizeof wal[0] + 5];
    uint16_t port[3];
    for (unsigned i = 0; i < 3; i++) {
        snprintf(wal[i], sizeof wal[i], "/tmp/semfsd-n%u-XXXXXX", i);
        int fd = mkstemp(wal[i]);
        assert(fd >= 0 && close(fd) == 0 && unlink(wal[i]) == 0);
        size_t len = strlen(wal[i]); // memcpy: sock always fits, no truncation
        memcpy(sock[i], wal[i], len);
        memcpy(sock[i] + len, ".sock", 6);
        unlink(sock[i]);
        do
            port[i] = free_port();
        while ((i > 0 && port[i] == port[0]) || (i > 1 && port[i] == port[1]));
    }
    // Seed a with a file so the chain has history to relay before writes.
    SfWal seed;
    static SfIndex seed_index;
    assert(sf_wal_open(&seed, wal[0], true, true));
    assert(sf_index_load(&seed_index, &seed));
    assert(sf_index_write(&seed_index, &seed, "/shared", 0, "s0", 2, NULL));
    assert(sf_wal_close(&seed));

    uint16_t a_ports[1] = {port[1]}, c_ports[1] = {port[1]};
    uint16_t b_ports[2] = {port[0], port[2]};
    uint32_t a_ids[1] = {502}, c_ids[1] = {502}, b_ids[2] = {501, 503};
    pid_t pid[3];
    pid[0] = spawn_peers(wal[0], sock[0], port[0], 501, a_ports, a_ids, 1);
    pid[1] = spawn_peers(wal[1], sock[1], port[1], 502, b_ports, b_ids, 2);
    pid[2] = spawn_peers(wal[2], sock[2], port[2], 503, c_ports, c_ids, 1);

    assert(wait_named(sock[2], "shared", "s0")); // a -> b -> c
    write_named(sock[2], "shared", "c1");        // c -> b -> a
    assert(wait_named(sock[0], "shared", "c1"));
    // Concurrent writes at both ends converge to one value everywhere.
    write_named(sock[0], "shared", "A2");
    write_named(sock[2], "shared", "C2");
    bool same = false;
    for (unsigned attempt = 0; attempt < 1000 && !same; attempt++) {
        same = (read_named(sock[0], "shared", "A2", 2) &&
                read_named(sock[1], "shared", "A2", 2) &&
                read_named(sock[2], "shared", "A2", 2)) ||
               (read_named(sock[0], "shared", "C2", 2) &&
                read_named(sock[1], "shared", "C2", 2) &&
                read_named(sock[2], "shared", "C2", 2));
        if (!same)
            sleep_ms(10);
    }
    assert(same);
    for (unsigned i = 0; i < 3; i++)
        stop_daemon(pid[i]);

    // c is gone for good: the operator retires it on b (offline CLI); the
    // RETIRE replicates to a over sync, and a then holds c's cut too.
    SfWal w;
    static SfIndex idx;
    assert(sf_wal_open(&w, wal[2], false, false) && sf_index_load(&idx, &w));
    uint32_t c_origin = idx.self;
    assert(sf_wal_close(&w));
    char cmd[160], line[160];
    snprintf(cmd, sizeof cmd, "./semfsd --wal %s --retire %" PRIu32, wal[1],
             c_origin);
    assert(system(cmd) == 0);
    snprintf(cmd, sizeof cmd, "./semfsd --wal %s --retire %" PRIu32, wal[1],
             c_origin + 1); // unknown origin: refused
    assert(system(cmd) != 0);
    pid[0] = spawn_peers(wal[0], sock[0], port[0], 501, a_ports, a_ids, 1);
    pid[1] = spawn_peers(wal[1], sock[1], port[1], 502, b_ports, b_ids, 1);
    write_named(sock[1], "shared", "R3"); // logged after the RETIRE on b
    assert(wait_named(sock[0], "shared", "R3"));
    for (unsigned i = 0; i < 2; i++)
        stop_daemon(pid[i]);
    snprintf(cmd, sizeof cmd, "./semfsd --wal %s --members", wal[0]);
    FILE *out = popen(cmd, "r");
    bool listed = false;
    assert(out);
    while (fgets(line, sizeof line, out)) {
        uint32_t origin = 0;
        char state[16];
        if (sscanf(line, "%" SCNu32 " %*s %15s", &origin, state) == 2 &&
            origin == c_origin)
            listed = !strcmp(state, "retired");
    }
    assert(pclose(out) == 0 && listed);
    for (unsigned i = 0; i < 3; i++)
        assert(unlink(wal[i]) == 0);
}

int main(int argc, char **argv)
{
    const char *chrono_path = argc > 1 ? argv[1] : "../chrono/chrono";
    char wal_a[] = "/tmp/semfsd-a-XXXXXX";
    char wal_b[] = "/tmp/semfsd-b-XXXXXX";
    char sock_a[] = "/tmp/semfsd-a-XXXXXX.sock";
    char sock_b[] = "/tmp/semfsd-b-XXXXXX.sock";
    int fd = mkstemp(wal_a);
    assert(fd >= 0);
    assert(close(fd) == 0);
    assert(unlink(wal_a) == 0);
    fd = mkstemp(wal_b);
    assert(fd >= 0);
    assert(close(fd) == 0);
    assert(unlink(wal_b) == 0);
    unlink(sock_a);
    unlink(sock_b);

    SfWal wal;
    assert(sf_wal_open(&wal, wal_a, true, true));
    uint64_t seq = 0;
    assert(sf_wal_append(&wal, SF_WAL_PUT, "p/e2e", 5, "v1", 2, &seq) &&
           seq == 1);
    assert(sf_wal_close(&wal));

    uint16_t port_a = free_port(), port_b = free_port();
    while (port_b == port_a)
        port_b = free_port();
    pid_t pid_b = spawn_daemon(wal_b, sock_b, port_b, port_a, 102, 101);
    int ready = connect_retry(sock_b);
    close(ready);
    pid_t pid_a = spawn_daemon(wal_a, sock_a, port_a, port_b, 101, 102);
    int client_read_one = connect_retry(sock_a);
    int client_write_one = connect_retry(sock_a);
    int client_read_two = connect_retry(sock_a);
    int clients[3] = {client_read_one, client_write_one, client_read_two};
    for (unsigned i = 0; i < 3; i++) {
        client_version(clients[i]);
        client_attach(clients[i], 1);
        assert(client_walk(clients[i], 1, 2, "e2e", 0, 2));
    }
    assert(client_open(client_read_one, 2, 0, 3));
    assert(client_open(client_write_one, 2, 1, 3));
    assert(client_open(client_read_two, 2, 0, 3));
    client_write(client_write_one, 2, "v2", 4);
    const uint8_t *session_data = NULL;
    size_t session_len = 0;
    assert(client_read(client_read_one, 2, 32, &session_data,
                       &session_len, 5));
    assert(session_len == 2 && !memcmp(session_data, "v2", 2));
    assert(client_read(client_read_two, 2, 32, &session_data,
                       &session_len, 5));
    assert(session_len == 2 && !memcmp(session_data, "v2", 2));
    for (unsigned i = 0; i < 3; i++)
        close(clients[i]);

    bool replicated = false;
    for (unsigned attempt = 0; attempt < 400; attempt++) {
        if (read_named(sock_b, "e2e", "v2", 2)) {
            replicated = true;
            break;
        }
        sleep_ms(10);
    }
    assert(replicated);

    write_named(sock_b, "e2e", "v3"); // b started empty: writes once caught up
    bool returned = false;
    for (unsigned attempt = 0; attempt < 400; attempt++) {
        if (read_named(sock_a, "e2e", "v3", 2)) {
            returned = true;
            break;
        }
        sleep_ms(10);
    }
    assert(returned);

    // Peer silent > 1 s closes the wirebus stream on both sides; sync must
    // reopen it rather than stall forever.
    assert(kill(pid_b, SIGSTOP) == 0);
    sleep_ms(1500);
    assert(kill(pid_b, SIGCONT) == 0);
    int client_c = connect_retry(sock_a);
    client_version(client_c);
    client_attach(client_c, 1);
    assert(client_walk(client_c, 1, 2, "e2e", 0, 2));
    assert(client_open(client_c, 2, 1, 3));
    client_write(client_c, 2, "v4", 4);
    close(client_c);
    bool resumed = false;
    for (unsigned attempt = 0; attempt < 400 && !resumed; attempt++) {
        resumed = read_named(sock_b, "e2e", "v4", 2);
        if (!resumed)
            sleep_ms(10);
    }
    assert(resumed);

    assert(kill(pid_a, SIGTERM) == 0);
    assert(kill(pid_b, SIGINT) == 0);
    int status_a = 0, status_b = 0;
    assert(waitpid(pid_a, &status_a, 0) == pid_a);
    assert(waitpid(pid_b, &status_b, 0) == pid_b);
    assert(WIFEXITED(status_a) && WEXITSTATUS(status_a) == 0);
    assert(WIFEXITED(status_b) && WEXITSTATUS(status_b) == 0);
    assert(access(sock_a, F_OK) != 0);
    assert(access(sock_b, F_OK) != 0);

    const uint8_t *value = NULL;
    size_t value_len = 0;
    static SfIndex index;
    const char *paths[2] = {wal_a, wal_b};
    for (unsigned i = 0; i < 2; i++) {
        assert(sf_wal_open(&wal, paths[i], false, false));
        assert(sf_index_load(&index, &wal));
        assert(sf_index_lookup(&index, "/e2e", &value, &value_len));
        assert(value_len == 2 && !memcmp(value, "v4", 2));
        assert(sf_wal_close(&wal));
        assert(unlink(paths[i]) == 0);
    }
    test_trace_sync(chrono_path);
    test_conflict_converges();
    test_three_node_chain();
    test_catch_up();
    puts("daemon tests passed");
    return 0;
}
