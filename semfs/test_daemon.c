#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700 // glibc < 2.12 shows pread/mkstemp only with XSI
#include "auth.h"
#include "index.h"
#include "p9.h"
#include "wal.h"

#undef NDEBUG // checks have side effects: never compile them out
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include "os.h"
// No fork: children are started with os_spawn, the proxy by running this
// program again. Commands for system() and popen() go through cmd.exe,
// which reads "./" as a switch.
#define SEMFSD ".\\semfsd"
#define popen _popen
#define pclose _pclose
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#define SEMFSD "./semfsd"
#endif

#include "monotime.h"
#ifndef _WIN32
#ifdef __linux__
#include <sys/prctl.h>
static void die_with_parent(void)
{
    (void)prctl(PR_SET_PDEATHSIG, SIGKILL);
}
#else
static void die_with_parent(void)
{
}
#endif
#endif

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

static void client_clunk(int fd, uint32_t fid, uint16_t tag)
{
    size_t pos = frame_begin(SF_P9_TCLUNK, tag);
    w32(&pos, fid);
    exchange(fd, frame_end(pos), SF_P9_RCLUNK, tag);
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

// Free for UDP sync and for TCP catch-up, which uses the same number. Taken
// from below the range the OS hands to bind(0) and outgoing connects: a
// daemon restarts on its old port, and meanwhile any connect could get it as
// its local port (Windows then refuses the listener: no SO_REUSEADDR there).
// OpenBSD hands out 1024-49151, FreeBSD 10000 and up, the rest higher. Each
// port goes out once per run, so no test meets an earlier one's sockets.
static uint16_t free_port(void)
{
#ifdef __OpenBSD__
    enum { FIRST = 49152, COUNT = 16000 };
#else
    enum { FIRST = 2000, COUNT = 8000 };
#endif
    static unsigned next;
    if (!next) // apart from another test run on the same host
        next = (unsigned)getpid() * 2654435761u ^ (unsigned)time(NULL);
    for (;;) {
        uint16_t port = (uint16_t)(FIRST + next++ % COUNT);
        int fd = socket(AF_INET, SOCK_DGRAM, 0);
        assert(fd >= 0);
        struct sockaddr_in address;
        memset(&address, 0, sizeof address);
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_ANY); // as semfsd binds it
        address.sin_port = htons(port);
        bool udp = bind(fd, (const struct sockaddr *)&address,
                        sizeof address) == 0;
        close(fd);
        int tcp = udp ? bind_tcp(port) : -1;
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
    char port_text[16], peer_text[40], session_text[16];
    char peer_session_text[16];
    snprintf(port_text, sizeof port_text, "%u", port);
    snprintf(peer_text, sizeof peer_text, "%s:%u", peer_host, peer_port);
    snprintf(session_text, sizeof session_text, "%u", session);
    snprintf(peer_session_text, sizeof peer_session_text, "%u", peer_session);
    char *args[] = {"semfsd", "--wal", (char *)wal, "--socket",
                    (char *)sock, "--sync-port", port_text,
                    "--sync-peer", peer_text, "--sync-session",
                    session_text, "--sync-peer-session",
                    peer_session_text, "--sync-key", (char *)sync_key,
                    NULL};
    if (!sync_key)
        args[13] = NULL;
#ifdef _WIN32
    pid_t pid = os_spawn("./semfsd", args, -1, -1, -1);
    assert(pid >= 0);
#else
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        die_with_parent();
        alarm(300); // survives execv: an aborted test leaves no orphan daemon
        execv("./semfsd", args);
        _exit(127);
    }
#endif
    return pid;
}

// <wal>.epoch with one peer: own epoch on line 0, then the peer's session
// and the highest epoch seen from it. Epochs start at the clock in seconds,
// so tests compare them rather than expect fixed values.
static void read_epochs(const char *path, unsigned peer, uint32_t *own,
                        uint32_t *seen)
{
    char text[64] = {0};
    unsigned a = 0, b = 1, session = 0, epoch = 0;
    FILE *file = fopen(path, "r");
    assert(file && fread(text, 1, sizeof text - 1, file) == 44);
    fclose(file);
    assert(sscanf(text, "%10u %10u\n%10u %10u\n", &a, &b, &session,
                  &epoch) == 4 &&
           a && !b && session == peer && epoch);
    *own = a;
    *seen = epoch;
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
#ifdef _WIN32
    char *args[] = {"chrono", "run",   "--wal",  (char *)wal_path, "--",
                    "cmd",    "/c",    "exit 0", NULL};
    pid_t child = os_spawn(chrono_path, args, -1, pipe_fd[1], -1);
    assert(child >= 0);
#else
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        die_with_parent();
        close(pipe_fd[0]);
        assert(dup2(pipe_fd[1], STDOUT_FILENO) >= 0);
        close(pipe_fd[1]);
        execl(chrono_path, chrono_path, "run", "--wal", wal_path, "--",
              "/bin/sh", "-c", "exit 0", (char *)NULL);
        _exit(127);
    }
#endif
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
#ifdef _WIN32
    int null = open("/dev/null", O_WRONLY);
    char *locked_args[] = {"chrono", "run", "--wal", wal_a, "--",
                           "cmd",    "/c",  "exit 0", NULL};
    pid_t locked = os_spawn(chrono_path, locked_args, -1, null, null);
    assert(null >= 0 && locked >= 0 && close(null) == 0);
#else
    pid_t locked = fork();
    assert(locked >= 0);
    if (!locked) {
        die_with_parent();
        if (!freopen("/dev/null", "w", stdout) ||
            !freopen("/dev/null", "w", stderr))
            _exit(127);
        execl(chrono_path, chrono_path, "run", "--wal", wal_a, "--",
              "/bin/sh", "-c", "exit 0", (char *)NULL);
        _exit(127);
    }
#endif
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
    uint32_t own[2], seen[2];
    for (unsigned i = 0; i < 2; i++) {
        // Both sides saw each other's epoch (b's refused run stops before the
        // epoch file). Line 0: own epoch; line 1: the peer's session and epoch.
        char epoch_path[64];
        snprintf(epoch_path, sizeof epoch_path, "%s.epoch", paths[i]);
        read_epochs(epoch_path, i ? 301 : 302, &own[i], &seen[i]);
        assert(unlink(epoch_path) == 0);
    }
    assert(own[0] == seen[1] && own[1] == seen[0]);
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
#ifdef _WIN32
    pid_t pid = os_spawn("./semfsd", args, -1, -1, -1);
    assert(pid >= 0);
#else
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        die_with_parent();
        alarm(300); // survives execv: an aborted test leaves no orphan daemon
        execv("./semfsd", args);
        _exit(127);
    }
#endif
    return pid;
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
            client_clunk(fd, 2, 5); // Rclunk commits the session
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
    pid_t pid_a = spawn_daemon(wal_a, sock_a, port_a, port_b, 501, 502);
    close(connect_retry(sock_a)); // sync starts now: after the epoch wait
    uint64_t start = wb_monotonic_ns();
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
    snprintf(cmd, sizeof cmd, SEMFSD " --wal %s --retire %" PRIu32, wal[1],
             c_origin);
    assert(system(cmd) == 0);
    snprintf(cmd, sizeof cmd, SEMFSD " --wal %s --retire %" PRIu32, wal[1],
             c_origin + 1); // unknown origin: refused
    assert(system(cmd) != 0);
    pid[0] = spawn_peers(wal[0], sock[0], port[0], 501, a_ports, a_ids, 1);
    pid[1] = spawn_peers(wal[1], sock[1], port[1], 502, b_ports, b_ids, 1);
    write_named(sock[1], "shared", "R3"); // logged after the RETIRE on b
    assert(wait_named(sock[0], "shared", "R3"));
    for (unsigned i = 0; i < 2; i++)
        stop_daemon(pid[i]);
    snprintf(cmd, sizeof cmd, SEMFSD " --wal %s --members", wal[0]);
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

// Runs ./semfsd to completion with output discarded; its exit code, or -1.
static int run_status(char **args)
{
    fflush(NULL); // or the child's freopen writes our buffer a second time
#ifdef _WIN32
    int null = open("/dev/null", O_WRONLY);
    pid_t pid = os_spawn("./semfsd", args, -1, null, null);
    assert(null >= 0 && pid >= 0 && close(null) == 0);
#else
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        die_with_parent();
        if (!freopen("/dev/null", "w", stdout) ||
            !freopen("/dev/null", "w", stderr))
            _exit(127);
        alarm(30);
        execv("./semfsd", args);
        _exit(127);
    }
#endif
    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

// Like spawn_peers, from a ready argument list; stderr to log when given.
static pid_t spawn_args(char **args, const char *log)
{
    fflush(NULL);
#ifdef _WIN32
    int err = log ? open(log, O_WRONLY | O_CREAT | O_TRUNC, 0644) : -1;
    assert(!log || err >= 0);
    pid_t pid = os_spawn("./semfsd", args, -1, -1, err);
    assert(pid >= 0 && (!log || close(err) == 0));
#else
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        die_with_parent();
        if (log && !freopen(log, "w", stderr))
            _exit(127);
        alarm(300); // survives execv: an aborted test leaves no orphan daemon
        execv("./semfsd", args);
        _exit(127);
    }
#endif
    return pid;
}

static void temp_name(char *path, size_t size, const char *tag)
{
    snprintf(path, size, "/tmp/semfsd-%s-XXXXXX", tag);
    int fd = mkstemp(path);
    assert(fd >= 0 && close(fd) == 0 && unlink(path) == 0);
}

static void write_file(const char *path, const void *data, size_t len,
                       mode_t mode)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, mode);
    assert(fd >= 0 && write(fd, data, len) == (ssize_t)len && close(fd) == 0);
    assert(chmod(path, mode) == 0);
}

static size_t read_file(const char *path, char *text, size_t size)
{
    FILE *file = fopen(path, "rb"); // Windows text mode stops at a 0x1a byte
    assert(file);
    size_t len = fread(text, 1, size - 1, file);
    text[len] = 0;
    fclose(file);
    return len;
}

static int connect_tcp(uint16_t port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in address;
    memset(&address, 0, sizeof address);
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(UINT32_C(0x7f000001));
    address.sin_port = htons(port);
    assert(fd >= 0 && connect(fd, (const struct sockaddr *)&address,
                              sizeof address) == 0);
    return fd;
}

// Milliseconds until the daemon closes fd (EOF or reset), at most limit_ms.
static unsigned ms_until_closed(int fd, unsigned limit_ms)
{
    uint64_t start = wb_monotonic_ns();
    struct pollfd p = {fd, POLLIN, 0};
    if (poll(&p, 1, (int)limit_ms) == 1) {
        uint8_t byte;
        assert(recv(fd, &byte, 1, 0) <= 0); // nothing is ever sent back
    }
    return (unsigned)((wb_monotonic_ns() - start) / 1000000u);
}

static bool try_create(const char *sock, const char *name)
{
    int fd = connect_retry(sock);
    client_version(fd);
    client_attach(fd, 1);
    size_t pos = frame_begin(SF_P9_TCREATE, 2);
    w32(&pos, 1);
    wstr(&pos, name);
    w32(&pos, 0644);
    request[pos++] = 1; // OWRITE
    (void)roundtrip(fd, frame_end(pos));
    bool ok = response[4] == SF_P9_RCREATE;
    if (ok)
        client_clunk(fd, 1, 3);
    close(fd);
    return ok;
}

// A new node takes no writes before it has read its peer's log once, however
// often it is restarted meanwhile.
static void test_new_node_restart(void)
{
    char wal_a[48], wal_b[48], sock_a[56], sock_b[56];
    temp_name(wal_a, sizeof wal_a, "na");
    temp_name(wal_b, sizeof wal_b, "nb");
    snprintf(sock_a, sizeof sock_a, "%s.sock", wal_a);
    snprintf(sock_b, sizeof sock_b, "%s.sock", wal_b);
    write_apart(wal_b, 7003, "a");
    uint16_t port_a = free_port(), port_b = free_port();
    while (port_b == port_a)
        port_b = free_port();
    pid_t pid_a = 0;
    for (unsigned run = 0; run < 2; run++) {
        pid_a = spawn_daemon(wal_a, sock_a, port_a, port_b, 411, 412);
        assert(!try_create(sock_a, "early"));
        if (!run)
            stop_daemon(pid_a);
    }
    pid_t pid_b = spawn_daemon(wal_b, sock_b, port_b, port_a, 412, 411);
    assert(wait_named(sock_a, "a", "A"));
    // Caught up, it logs a write of its own, so that after a restart it
    // writes again with the peer away.
    static SfIndex index;
    SfWal wal;
    bool own = false;
    for (unsigned i = 0; i < 50 && !own; i++) {
        if (i) {
            pid_a = spawn_daemon(wal_a, sock_a, port_a, port_b, 411, 412);
            close(connect_retry(sock_a));
        }
        sleep_ms(300);
        stop_daemon(pid_a); // the log is locked while it runs
        sf_index_init(&index);
        assert(sf_wal_open(&wal, wal_a, false, false) &&
               sf_index_load(&index, &wal));
        own = sf_index_vv(&index, index.self) == 1;
        sf_index_free(&index);
        assert(sf_wal_close(&wal));
    }
    assert(own);
    stop_daemon(pid_b);
    pid_a = spawn_daemon(wal_a, sock_a, port_a, port_b, 411, 412);
    assert(try_create(sock_a, "alone"));
    stop_daemon(pid_a);
    assert(unlink(wal_a) == 0 && unlink(wal_b) == 0);
}

// Empty RPC fragments that never end a call: the client is dropped, and the
// daemon goes on serving. Started without stdin, stdout and stderr, it must
// not write its warnings into the WAL either.
static void test_nfs_fragments(void)
{
    char wal[48], sock[56], port_text[16];
    temp_name(wal, sizeof wal, "nf");
    snprintf(sock, sizeof sock, "%s.sock", wal);
    write_apart(wal, 7004, "a");
    uint16_t port = free_port(), sync_port = free_port();
    while (sync_port == port)
        sync_port = free_port();
    char sync_text[16];
    snprintf(port_text, sizeof port_text, "%u", port);
    snprintf(sync_text, sizeof sync_text, "%u", sync_port);
    char *args[] = {"semfsd", "--wal", wal, "--socket", sock, "--nfs-port",
                    port_text, "--sync-port", sync_text, "--sync-session", "1",
                    "--sync-peer", "127.0.0.1:9", "--sync-peer-session", "2",
                    NULL};
#ifdef _WIN32
    pid_t pid = spawn_args(args, NULL);
#else
    fflush(NULL);
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        die_with_parent();
        close(0);
        close(1);
        close(2);
        alarm(300);
        execv("./semfsd", args);
        _exit(127);
    }
#endif
    assert(wait_named(sock, "a", "A"));
    static const uint8_t empty[16384];
    int fd = connect_tcp(port);
    assert(send(fd, empty, sizeof empty, 0) > 0);
    assert(ms_until_closed(fd, 5000) < 2000);
    close(fd);
    assert(read_named(sock, "a", "A", 1));
    stop_daemon(pid);
    SfWal w;
    static SfIndex index;
    assert(sf_wal_open(&w, wal, false, false) && sf_index_load(&index, &w) &&
           sf_wal_close(&w) && unlink(wal) == 0);
}

// Operator mistakes and broken environments: semfsd must refuse to start
// (exit 2 for arguments, 1 for the environment) and never half-start.
static void test_startup(void)
{
    char wal[48], sock[56], key[48], epoch[56], text[512];
    temp_name(wal, sizeof wal, "st");
    snprintf(sock, sizeof sock, "%s.sock", wal);
    snprintf(epoch, sizeof epoch, "%s.epoch", wal);
    temp_name(key, sizeof key, "stkey");
    uint8_t secret[32];
    memset(secret, 0x5a, sizeof secret);
    write_file(key, secret, sizeof secret, 0600);
    { // history, so the daemon is not a fresh node waiting for its peers
        SfWal w;
        static SfIndex idx;
        assert(sf_wal_open(&w, wal, true, true) && sf_index_load(&idx, &w) &&
               sf_index_write(&idx, &w, "/alive", 0, "yes", 3, NULL) &&
               sf_wal_close(&w));
    }
    char *W = wal, *S = sock, *K = key;
    char *bad[][24] = {
        {"semfsd", NULL},
        {"semfsd", "--wal", W, NULL},
        {"semfsd", "--wal", W, "--socket", NULL},
        {"semfsd", "--wal", W, "--socket", S, "--bogus", NULL},
        {"semfsd", "--wal", W, "--socket", S, "--sync-port", "", NULL},
        {"semfsd", "--wal", W, "--socket", S, "--sync-port", "0", NULL},
        {"semfsd", "--wal", W, "--socket", S, "--index-mem", "0", NULL},
        {"semfsd", "--wal", W, "--socket", S, "--index-mem", "x", NULL},
        {"semfsd", "--wal", W, "--socket", S, "--index-mem", NULL},
        {"semfsd", "--wal", W, "--socket", S, "--sync-port", "65536", NULL},
        {"semfsd", "--wal", W, "--socket", S, "--sync-port", "31x", NULL},
        {"semfsd", "--wal", W, "--socket", S, "--sync-port", "99999999999",
         NULL},
        {"semfsd", "--wal", W, "--socket", S, "--sync-key", K, NULL},
        {"semfsd", "--wal", W, "--socket", S, "--sync-port", "1", NULL},
        {"semfsd", "--wal", W, "--socket", S, "--sync-port", "1",
         "--sync-session", "1", "--sync-peer", "127.0.0.1", NULL},
        {"semfsd", "--wal", W, "--socket", S, "--sync-port", "1",
         "--sync-session", "1", "--sync-peer", ":2", NULL},
        {"semfsd", "--wal", W, "--socket", S, "--sync-port", "1",
         "--sync-session", "1", "--sync-peer", "[::1:2", NULL},
        {"semfsd", "--wal", W, "--socket", S, "--sync-port", "1",
         "--sync-session", "1", "--sync-peer", "127.0.0.1:123456", NULL},
        {"semfsd", "--wal", W, "--socket", S, "--sync-port", "1",
         "--sync-session", "1", "--sync-peer", "127.0.0.1:0", NULL},
        {"semfsd", "--wal", W, "--socket", S, "--sync-port", "1",
         "--sync-session", "0", NULL},
        {"semfsd", "--wal", W, "--socket", S, "--sync-port", "1",
         "--sync-session", "1", "--sync-peer", "127.0.0.1:2", NULL},
        {"semfsd", "--wal", W, "--socket", S, "--sync-port", "1",
         "--sync-session", "1", "--sync-peer", "127.0.0.1:2",
         "--sync-peer-session", "1", NULL},
        {"semfsd", "--wal", W, "--socket", S, "--sync-port", "1",
         "--sync-session", "1", "--sync-peer", "127.0.0.1:2",
         "--sync-peer-session", "0", NULL},
        {"semfsd", "--wal", W, "--socket", S, "--sync-port", "1",
         "--sync-session", "1", "--sync-peer", "127.0.0.1:2",
         "--sync-peer-session", "2", "--sync-peer", "127.0.0.1:3",
         "--sync-peer-session", "2", NULL},
        {"semfsd", "--wal", W, "--socket", S, "--sync-port", "1",
         "--sync-session", "1", "--sync-peer", "127.0.0.1:2",
         "--sync-peer-session", "2", "--sync-peer", "[::1]:3",
         "--sync-peer-session", "3", NULL},
        {"semfsd", "--wal", W, "--members", "--socket", S, NULL},
        {"semfsd", "--wal", W, "--members", "--retire", "5", NULL},
        {"semfsd", "--wal", W, "--retire", "0", NULL},
        {"semfsd", "--wal", W, "--retire", "x", NULL},
    };
    for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        if (run_status(bad[i]) != 2) {
            fprintf(stderr, "startup case %u: expected exit 2\n", i);
            assert(0);
        }
    }
    char host[300] = "", *long_host[] = {"semfsd", "--wal", W, "--socket", S,
                                         "--sync-port", "1", "--sync-session",
                                         "1", "--sync-peer", host, NULL};
    memset(host, 'h', 280);
    memcpy(host + 280, ":2", 3);
    assert(run_status(long_host) == 2);
    char *help[] = {"semfsd", "--help", NULL};
    assert(run_status(help) == 0);

    // Peers: 8 accepted, a 9th address or session refused.
    uint16_t own = free_port(), peer_ports[9];
    static char peer_text[9][32], id_text[9][16], own_text[16];
    snprintf(own_text, sizeof own_text, "%u", own);
    char *eight[48] = {"semfsd", "--wal", W, "--socket", S, "--sync-port",
                       own_text, "--sync-session", "100", "--sync-key", K};
    unsigned n = 11;
    for (unsigned i = 0; i < 9; i++) {
        do
            peer_ports[i] = free_port();
        while (peer_ports[i] == own);
        snprintf(peer_text[i], sizeof peer_text[i], "127.0.0.1:%u",
                 peer_ports[i]);
        snprintf(id_text[i], sizeof id_text[i], "%u", 101 + i);
        eight[n++] = "--sync-peer";
        eight[n++] = peer_text[i];
        eight[n++] = "--sync-peer-session";
        eight[n++] = id_text[i];
    }
    eight[n] = NULL;
    assert(run_status(eight) == 2);
    char *swapped[48];
    memcpy(swapped, eight, sizeof swapped);
    swapped[n - 4] = "--sync-peer-session"; // 8 addresses, 9 sessions
    swapped[n - 3] = id_text[7];
    swapped[n - 2] = "--sync-peer-session";
    swapped[n - 1] = id_text[8];
    swapped[n] = NULL;
    assert(run_status(swapped) == 2);
    eight[n - 4] = NULL;
    pid_t pid = spawn_args(eight, NULL);
    close(connect_retry(sock));
    // One epoch line for us, one per peer, all fsynced before any packet.
    assert(read_file(epoch, text, sizeof text) == 22 * 9);
    unsigned first_epoch = 0, unused = 1;
    assert(sscanf(text, "%10u %10u\n", &first_epoch, &unused) == 2 &&
           first_epoch && !unused &&
           !memcmp(text + 22, "0000000101 0000000000\n", 22));

    // The catch-up port: an authenticated hello within 2 s, one stream at a
    // time, anything else closed at once. 9P keeps working throughout.
    uint64_t opened = wb_monotonic_ns();
    int idle = connect_tcp(own);
    sleep_ms(100); // accepted first: the stream slot is now taken
    int second = connect_tcp(own);
    assert(ms_until_closed(second, 2000) < 500);
    close(second);
    (void)ms_until_closed(idle, 5000);
    unsigned idle_ms = (unsigned)((wb_monotonic_ns() - opened) / 1000000u);
    printf("catch-up hello timeout: %u ms\n", idle_ms);
    assert(idle_ms >= 1950 && idle_ms < 3500);
    close(idle);
    uint8_t garbage[41] = {0, 39};
    for (unsigned i = 2; i < sizeof garbage; i++)
        garbage[i] = (uint8_t)(i * 29);
    int forged = connect_tcp(own);
    assert(send(forged, garbage, sizeof garbage, 0) == (ssize_t)sizeof garbage);
    assert(ms_until_closed(forged, 2000) < 500);
    close(forged);
    int cut = connect_tcp(own);
    assert(send(cut, garbage, 10, 0) == 10);
    close(cut); // half a hello, then gone
    int stray = socket(AF_INET, SOCK_DGRAM, 0); // not a configured peer
    struct sockaddr_in to;
    memset(&to, 0, sizeof to);
    to.sin_family = AF_INET;
    to.sin_addr.s_addr = htonl(UINT32_C(0x7f000001));
    to.sin_port = htons(own);
    assert(stray >= 0 && sendto(stray, garbage, sizeof garbage, 0,
                                (const struct sockaddr *)&to,
                                sizeof to) == (ssize_t)sizeof garbage);
    close(stray);
    assert(read_named(sock, "alive", "yes", 3));

    // A second daemon on the same WAL fails on the lock, the running one
    // keeps it. A taken UDP port fails the start.
    char sock2[64];
    snprintf(sock2, sizeof sock2, "%s2", sock);
    char *same_wal[] = {"semfsd", "--wal", W, "--socket", sock2, NULL};
    assert(run_status(same_wal) == 1);
    assert(access(sock2, F_OK) != 0);
    assert(read_named(sock, "alive", "yes", 3));
    stop_daemon(pid);
    assert(access(sock, F_OK) != 0);
    char wal2[48];
    temp_name(wal2, sizeof wal2, "st2");
    char port_text[16], peer[32];
    uint16_t port = free_port(); // own may still hold TIME_WAIT entries
    snprintf(port_text, sizeof port_text, "%u", port);
    snprintf(peer, sizeof peer, "127.0.0.1:%u", peer_ports[0]);
    int taken = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in address;
    memset(&address, 0, sizeof address);
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    assert(taken >= 0 &&
           bind(taken, (const struct sockaddr *)&address, sizeof address) == 0);
    char *busy[] = {"semfsd", "--wal", wal2, "--socket", sock2, "--sync-port",
                    port_text, "--sync-session", "1", "--sync-peer", peer,
                    "--sync-peer-session", "2", "--sync-key", K, NULL};
    assert(run_status(busy) == 1);
    assert(access(sock2, F_OK) != 0);
    close(taken);
    // TCP port taken: the daemon warns and syncs over UDP only.
    taken = socket(AF_INET, SOCK_STREAM, 0);
    assert(taken >= 0 &&
           bind(taken, (const struct sockaddr *)&address, sizeof address) == 0 &&
           listen(taken, 1) == 0);
    pid = spawn_args(busy, "/dev/null");
    close(connect_retry(sock2));
    stop_daemon(pid);
    close(taken);
    char epoch2[64];
    snprintf(epoch2, sizeof epoch2, "%s.epoch", wal2);
    assert(unlink(epoch2) == 0 && unlink(wal2) == 0);

    // The epoch file: missing key, short key, unusable or damaged file.
    char *keyed[] = {"semfsd", "--wal", W, "--socket", S, "--sync-port",
                     port_text, "--sync-session", "1", "--sync-peer", peer,
                     "--sync-peer-session", "2", "--sync-key", K, NULL};
    keyed[14] = "/nonexistent/semfsd.key";
    assert(run_status(keyed) == 1);
    keyed[14] = K;
    write_file(key, secret, 16, 0600);
    assert(run_status(keyed) == 1);
    write_file(key, secret, sizeof secret, 0600);
    const char *broken[] = {
        "0000000001 0000000000\n0000000002 00000", // torn line
        "4294967295 0000000000\n",                 // own epoch used up
        "0000000001 0000000000\nxxxxxxxxxx 0000000001\n",
    };
    for (unsigned i = 0; i < 3; i++) {
        write_file(epoch, broken[i], strlen(broken[i]), 0600);
        assert(run_status(keyed) == 1);
        assert(read_file(epoch, text, sizeof text) == strlen(broken[i]));
    }
    assert(unlink(epoch) == 0 && mkdir(epoch, 0700) == 0);
    assert(run_status(keyed) == 1);
    assert(rmdir(epoch) == 0);
    // Old single-peer file: line 0 holds the peer epoch as second field.
    // Peer lines: the highest epoch per session wins, unknown ones drop.
    const char *legacy = "0000000005 0000000007\n";
    write_file(epoch, legacy, strlen(legacy), 0600);
    char *wifi[17];
    memcpy(wifi, keyed, sizeof keyed);
    wifi[15] = "--wifi";
    wifi[16] = NULL;
    pid = spawn_args(wifi, NULL);
    close(connect_retry(sock));
    stop_daemon(pid);
    uint32_t own_epoch = 0, seen = 0;
    read_epochs(epoch, 2, &own_epoch, &seen);
    assert(own_epoch > 5 && seen == 7);
    const char *lines = "0000000009 0000000000\n0000000002 0000000003\n"
                        "0000000077 0000000050\n0000000002 0000000004\n";
    write_file(epoch, lines, strlen(lines), 0600);
    pid = spawn_args(keyed, NULL);
    close(connect_retry(sock));
    stop_daemon(pid);
    read_epochs(epoch, 2, &own_epoch, &seen);
    assert(own_epoch > 9 && seen == 4);

    // SIGTERM as soon as a client can connect still stops cleanly (exit 0,
    // socket removed). It used to land before the handlers in ~4% of starts.
    char *quick[] = {"semfsd", "--wal", W, "--socket", S, NULL};
    for (unsigned i = 0; i < 100; i++) {
        pid = spawn_args(quick, NULL);
        int fd;
        for (unsigned tries = 0; (fd = connect_once(sock)) < 0; tries++) {
            assert(tries < 20000); // 0.2 ms steps: land just after listen()
            nanosleep(&(struct timespec){0, 200000}, NULL);
        }
        close(fd);
        stop_daemon(pid);
        assert(access(sock, F_OK) != 0);
    }

    // A socket path that is a regular file is never replaced.
    write_file(sock, "keep", 4, 0600);
    char *plain[] = {"semfsd", "--wal", W, "--socket", S, NULL};
    assert(run_status(plain) == 1);
    assert(run_status(keyed) == 1); // also with sync sockets to close again
    assert(read_file(sock, text, sizeof text) == 4 && !strcmp(text, "keep"));
    char *members[] = {"semfsd", "--wal", "/nonexistent/semfsd.wal",
                       "--members", NULL};
    assert(run_status(members) == 1);
    assert(unlink(sock) == 0 && unlink(epoch) == 0 && unlink(wal) == 0 &&
           unlink(key) == 0);
}

// Network faults between two daemons, injected by a proxy in a child
// process. UDP: a seeded generator drops, duplicates, corrupts or delays
// each datagram (both directions, data and SACK alike). TCP catch-up from A
// to B: stream n follows plan[n]; a connection the receiver refuses (its
// one stream slot is busy) closes before the hello reply and does not count.
enum { PLAN_HELLO, PLAN_PASS, PLAN_MILESTONE, PLAN_CUT, PLAN_STALL };
enum { PROXY_PIPES = 4, MILESTONE_BYTES = 150000, CUT_BYTES = 60007 };

typedef struct {
    int in, out;      // in: from the connecting sender; out: to the receiver
    int plan;
    size_t forwarded, replied; // sender -> receiver, receiver -> sender
    unsigned direction;
    uint64_t started, stalled;
    bool told;
} ProxyPipe;

typedef struct {
    uint32_t dropped, duplicated, corrupted, delayed, passed, connections;
} ProxyStats;

static volatile sig_atomic_t proxy_stop;

static void proxy_signal(int signal_number)
{
    (void)signal_number;
    proxy_stop = 1;
}

static uint32_t proxy_rng = 0x5eed1234u;

static uint32_t proxy_next(void)
{
    proxy_rng ^= proxy_rng << 13; // xorshift32: same faults on every run
    proxy_rng ^= proxy_rng >> 17;
    proxy_rng ^= proxy_rng << 5;
    return proxy_rng;
}

static void set_address(struct sockaddr_in *address, uint16_t port)
{
    memset(address, 0, sizeof *address);
    address->sin_family = AF_INET;
    address->sin_addr.s_addr = htonl(UINT32_C(0x7f000001));
    address->sin_port = htons(port);
}

static int proxy_udp(uint16_t port)
{
    struct sockaddr_in address;
    set_address(&address, port);
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    assert(fd >= 0 &&
           bind(fd, (const struct sockaddr *)&address, sizeof address) == 0);
    assert(fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK) == 0);
    return fd;
}

static void proxy_send(int fd, uint16_t port, const uint8_t *bytes,
                       size_t len)
{
    struct sockaddr_in address;
    set_address(&address, port);
    (void)sendto(fd, bytes, len, 0, (const struct sockaddr *)&address,
                 sizeof address);
}

// Moves what is readable from one side to the other; false at EOF/error.
static bool proxy_copy(int from, int to, size_t limit, size_t *moved)
{
    static uint8_t chunk[16384];
    if (limit > sizeof chunk)
        limit = sizeof chunk;
    if (!limit)
        return true;
    ssize_t got = recv(from, chunk, limit, 0); // nonblocking sockets
    if (got < 0)
        return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
    if (got == 0)
        return false;
    for (ssize_t sent = 0; sent < got;) {
        ssize_t n = send(to, chunk + sent, (size_t)(got - sent), 0);
        struct pollfd room = {to, POLLOUT, 0};
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) &&
            poll(&room, 1, 1000) == 1)
            continue;
        if (n <= 0)
            return false;
        sent += n;
    }
    if (moved)
        *moved += (size_t)got;
    return true;
}

static void proxy_close(ProxyPipe *pipe)
{
    close(pipe->in);
    close(pipe->out);
    pipe->in = pipe->out = -1;
}

static void proxy_report(int report, char event, uint32_t value)
{
    uint8_t message[5] = {(uint8_t)event};
    memcpy(message + 1, &value, 4);
    assert(write(report, message, sizeof message) == (ssize_t)sizeof message);
}

// face_b is B as A sees it, face_a is A as B sees it.
static void proxy_run(uint16_t face_a, uint16_t face_b, uint16_t port_a,
                      uint16_t port_b, const int *plan, unsigned plan_count,
                      int report)
{
#ifdef _WIN32
    signal(SIGBREAK, proxy_signal); // kill(SIGTERM) sends CTRL_BREAK
#else
    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, proxy_signal);
    const char *limit = getenv("SEMFS_PROXY_SECONDS");
    unsigned seconds = limit ? (unsigned)strtoul(limit, NULL, 10) : 120;
    if (seconds)
        alarm(seconds);
#endif
    int udp[2] = {proxy_udp(face_b), proxy_udp(face_a)};
    uint16_t udp_to[2] = {port_b, port_a};
    int listener[2];
    uint16_t tcp_to[2] = {port_b, port_a};
    for (unsigned d = 0; d < 2; d++) {
        listener[d] = bind_tcp(d ? face_a : face_b);
        assert(listener[d] >= 0 && listen(listener[d], 4) == 0);
        assert(fcntl(listener[d], F_SETFL,
                     fcntl(listener[d], F_GETFL, 0) | O_NONBLOCK) == 0);
    }
    ProxyPipe pipes[PROXY_PIPES];
    for (unsigned i = 0; i < PROXY_PIPES; i++)
        pipes[i].in = pipes[i].out = -1;
    ProxyStats stats;
    memset(&stats, 0, sizeof stats);
    uint8_t held[2][2048];
    size_t held_len[2] = {0, 0};
    uint64_t held_at[2] = {0, 0};
    unsigned a_to_b = 0;
    while (!proxy_stop) {
        struct pollfd fds[4 + 2 * PROXY_PIPES];
        nfds_t count = 0;
        for (unsigned d = 0; d < 2; d++) {
            fds[count++] = (struct pollfd){udp[d], POLLIN, 0};
            fds[count++] = (struct pollfd){listener[d], POLLIN, 0};
        }
        for (unsigned i = 0; i < PROXY_PIPES; i++) {
            if (pipes[i].in < 0)
                continue;
            fds[count++] = (struct pollfd){pipes[i].in, POLLIN, 0};
            fds[count++] = (struct pollfd){pipes[i].out, POLLIN, 0};
        }
        (void)poll(fds, count, 2);
        uint64_t now = wb_monotonic_ns();
        for (unsigned d = 0; d < 2; d++) {
            uint8_t packet[2048];
            ssize_t got;
            while ((got = recv(udp[d], packet, sizeof packet, 0)) > 0) {
                int out = udp[1 - d];
                // The soak lowers every fault rate; default tests use 100%.
                const char *pct = getenv("SEMFS_PROXY_FAULT_PERCENT");
                unsigned scale = pct ? (unsigned)strtoul(pct, NULL, 10) : 100;
                if (scale > 100)
                    scale = 100;
                uint32_t roll;
                uint32_t drop, dup, corrupt, delay;
                if (scale == 100) {
                    roll = proxy_next() % 100;
                    drop = 8;
                    dup = 13;
                    corrupt = 18;
                    delay = 28;
                } else {
                    roll = proxy_next() % 10000;
                    drop = 800 * scale / 100;
                    dup = 1300 * scale / 100;
                    corrupt = 1800 * scale / 100;
                    delay = 2800 * scale / 100;
                }
                if (roll < drop) {
                    stats.dropped++;
                    continue;
                }
                if (roll < dup) {
                    stats.duplicated++;
                    proxy_send(out, udp_to[d], packet, (size_t)got);
                } else if (roll < corrupt) {
                    stats.corrupted++;
                    packet[proxy_next() % (uint32_t)got] ^=
                        (uint8_t)(1u << (proxy_next() % 8));
                } else if (roll < delay && !held_len[d]) {
                    stats.delayed++; // goes out behind the next datagram
                    memcpy(held[d], packet, (size_t)got);
                    held_len[d] = (size_t)got;
                    held_at[d] = now;
                    continue;
                }
                stats.passed++;
                proxy_send(out, udp_to[d], packet, (size_t)got);
                if (held_len[d]) {
                    proxy_send(out, udp_to[d], held[d], held_len[d]);
                    held_len[d] = 0;
                }
            }
            if (held_len[d] && now - held_at[d] > 20000000u) {
                proxy_send(udp[1 - d], udp_to[d], held[d], held_len[d]);
                held_len[d] = 0;
            }
            int in = accept(listener[d], NULL, NULL);
            if (in < 0)
                continue;
            int out = socket(AF_INET, SOCK_STREAM, 0);
            struct sockaddr_in address;
            set_address(&address, tcp_to[d]);
            ProxyPipe *pipe = NULL;
            for (unsigned i = 0; !pipe && i < PROXY_PIPES; i++)
                if (pipes[i].in < 0)
                    pipe = &pipes[i];
            // Bounded: a blocking connect that the kernel retries for seconds
            // (seen on OpenBSD) would stop all UDP forwarding meanwhile.
            int error = out < 0 ? -1 : 0;
            socklen_t error_len = sizeof error;
            struct pollfd done = {out, POLLOUT, 0};
            if (!error)
                assert(fcntl(out, F_SETFL, fcntl(out, F_GETFL, 0) | O_NONBLOCK) == 0);
            if (!error && connect(out, (const struct sockaddr *)&address,
                                  sizeof address) != 0 &&
                (errno != EINPROGRESS || poll(&done, 1, 100) != 1 ||
                 getsockopt(out, SOL_SOCKET, SO_ERROR, &error, &error_len) != 0))
                error = -1;
            if (!pipe || error) {
                close(in); // receiver down: the sender retries later
                if (out >= 0)
                    close(out);
                continue;
            }
            assert(fcntl(in, F_SETFL, fcntl(in, F_GETFL, 0) | O_NONBLOCK) == 0);
            *pipe = (ProxyPipe){in, out, PLAN_HELLO, 0, 0, d, now, 0, false};
        }
        for (unsigned i = 0; i < PROXY_PIPES; i++) {
            ProxyPipe *p = &pipes[i];
            if (p->in < 0)
                continue;
            if (p->plan == PLAN_HELLO && p->replied >= 41) { // accepted
                stats.connections++;
                unsigned index = p->direction ? plan_count : a_to_b++;
                p->plan = index < plan_count ? plan[index] : PLAN_PASS;
                p->started = now;
                if (p->plan == PLAN_STALL)
                    p->stalled = now;
            }
            size_t limit = SIZE_MAX;
            if (p->plan == PLAN_HELLO || p->plan == PLAN_STALL) {
                limit = p->forwarded < 41 ? 41 - p->forwarded : 0;
            } else if (p->plan == PLAN_MILESTONE) { // ~1 MB/s, so it is caught midway
                size_t budget = 16384 + (size_t)((now - p->started) / 1000u);
                limit = budget > p->forwarded ? budget - p->forwarded : 0;
            } else if (p->plan == PLAN_CUT) {
                limit = CUT_BYTES - p->forwarded;
            }
            bool ok = proxy_copy(p->in, p->out, limit, &p->forwarded) &&
                      proxy_copy(p->out, p->in, SIZE_MAX, &p->replied);
            if (p->plan == PLAN_MILESTONE && !p->told &&
                p->forwarded >= MILESTONE_BYTES) { // still throttled after
                proxy_report(report, 'M', (uint32_t)p->forwarded);
                p->told = true;
            }
            if (ok && p->plan == PLAN_CUT && p->forwarded == CUT_BYTES) {
                proxy_report(report, 'C', (uint32_t)p->forwarded);
                ok = false; // mid-frame: both sides see the stream break
            }
            if (!ok && p->plan == PLAN_STALL)
                proxy_report(report, 'S',
                             (uint32_t)((now - p->stalled) / 1000000u));
            if (!ok)
                proxy_close(p);
        }
    }
    uint8_t message[1 + sizeof stats] = {'Z'};
    memcpy(message + 1, &stats, sizeof stats);
    assert(write(report, message, sizeof message) == (ssize_t)sizeof message);
    _exit(0);
}

static uint32_t proxy_event(int report, char expected, unsigned limit_ms)
{
    struct pollfd p = {report, POLLIN, 0};
    assert(poll(&p, 1, (int)limit_ms) == 1);
    uint8_t message[5];
    assert(read(report, message, sizeof message) == (ssize_t)sizeof message);
    if (message[0] != (uint8_t)expected) {
        fprintf(stderr, "proxy event %c, expected %c\n", message[0], expected);
        assert(0);
    }
    uint32_t value;
    memcpy(&value, message + 1, 4);
    return value;
}

static void seed_records(const char *path, unsigned count, uint32_t *origin)
{
    SfWal wal;
    static SfIndex index;
    assert(sf_wal_open(&wal, path, true, true) && sf_index_load(&index, &wal) &&
           sf_index_ensure_self(&index, &wal));
    *origin = index.self;
    static uint8_t value[60000];
    char key[16];
    for (unsigned i = 0; i < count; i++) { // commit: no fsync per record
        // Mostly small records; every 997th spans several fragments, and
        // one is near the 64 KiB file limit (61 fragments).
        size_t len = i == count / 2 ? sizeof value : i % 997 ? 200 : 3000;
        int n = snprintf(key, sizeof key, "p/n%u", i % 50);
        memset(value, (int)(i & 0xff), len);
        assert(sf_index_commit(&index, &wal, SF_WAL_PUT, (const uint8_t *)key,
                               (size_t)n, value, len, NULL));
    }
    assert(sf_index_write(&index, &wal, "/done", 0, "Y", 1, NULL)); // syncs
    assert(sf_wal_close(&wal));
}

static void expect_same(const char *wal_a, const char *wal_b,
                        const uint32_t *origins, unsigned origin_count,
                        const char *const *keys, unsigned key_count)
{
    static SfIndex ia, ib;
    SfWal wa, wb;
    assert(sf_wal_open(&wa, wal_a, false, false) &&
           sf_wal_open(&wb, wal_b, false, false));
    assert(sf_index_load(&ia, &wa) && sf_index_load(&ib, &wb));
    for (unsigned i = 0; i < origin_count; i++)
        assert(sf_index_vv(&ia, origins[i]) == sf_index_vv(&ib, origins[i]));
    for (unsigned i = 0; i < key_count; i++) {
        const uint8_t *va = NULL, *vb = NULL;
        size_t la = 0, lb = 0;
        assert(sf_index_lookup(&ia, keys[i], &va, &la) &&
               sf_index_lookup(&ib, keys[i], &vb, &lb) && la == lb &&
               !memcmp(va, vb, la));
    }
    assert(ia.entry_count == ib.entry_count);
    assert(sf_wal_close(&wa) && sf_wal_close(&wb));
}

// A catch-up of 8000 records over a lossy, reordering, corrupting UDP path
// while the TCP stream is killed with its receiver, cut mid-frame, killed
// with its sender (SIGTERM), and with SEMFS_TEST_SLOW=1 also blackholed
// until the 5 s timeout. Both nodes must end with identical state, and the
// nonce epochs must survive both restarts.
static void test_faults(const char *key_path)
{
    char wal_a[48], wal_b[48], sock_a[56], sock_b[56], epoch[64];
    temp_name(wal_a, sizeof wal_a, "fa");
    temp_name(wal_b, sizeof wal_b, "fb");
    snprintf(sock_a, sizeof sock_a, "%s.sock", wal_a);
    snprintf(sock_b, sizeof sock_b, "%s.sock", wal_b);
    uint32_t origins[2] = {0, 0};
    seed_records(wal_a, 8000, &origins[0]);
    uint16_t ports[4];
    for (unsigned i = 0; i < 4; i++) {
        bool fresh;
        do {
            ports[i] = free_port();
            fresh = true;
            for (unsigned j = 0; j < i; j++)
                fresh = fresh && ports[j] != ports[i];
        } while (!fresh);
    }
    uint16_t port_a = ports[0], port_b = ports[1], face_a = ports[2],
             face_b = ports[3];
    bool slow = getenv("SEMFS_TEST_SLOW") != NULL;
    int plan[4] = {PLAN_MILESTONE, PLAN_CUT, PLAN_MILESTONE,
                   slow ? PLAN_STALL : PLAN_PASS};
    int report[2];
    assert(pipe(report) == 0);
    fflush(NULL);
#ifdef _WIN32
    static char numbers[8][16];
    char *again[11] = {"test_daemon", "--proxy"};
    const int values[8] = {face_a,  face_b,  port_a,  port_b,
                           plan[0], plan[1], plan[2], plan[3]};
    for (unsigned i = 0; i < 8; i++) {
        snprintf(numbers[i], sizeof numbers[i], "%d", values[i]);
        again[2 + i] = numbers[i];
    }
    pid_t proxy = os_spawn(os_self(), again, -1, report[1], -1);
    assert(proxy >= 0);
#else
    pid_t proxy = fork();
    assert(proxy >= 0);
    if (!proxy) {
        die_with_parent();
        close(report[0]);
        proxy_run(face_a, face_b, port_a, port_b, plan, 4, report[1]);
    }
#endif
    close(report[1]);
    sync_key = key_path;
    pid_t pid_b = spawn_daemon(wal_b, sock_b, port_b, face_a, 602, 601);
    close(connect_retry(sock_b));
    pid_t pid_a = spawn_daemon(wal_a, sock_a, port_a, face_b, 601, 602);
    uint64_t start = wb_monotonic_ns();

    proxy_event(report[0], 'M', 10000); // receiver dies mid-stream
    assert(kill(pid_b, SIGKILL) == 0 && waitpid(pid_b, NULL, 0) == pid_b);
    pid_b = spawn_daemon(wal_b, sock_b, port_b, face_a, 602, 601);
    proxy_event(report[0], 'C', 10000);
    proxy_event(report[0], 'M', 10000); // sender stopped mid-stream
    stop_daemon(pid_a);
    pid_a = spawn_daemon(wal_a, sock_a, port_a, face_b, 601, 602);
    if (slow) {
        uint32_t ms = proxy_event(report[0], 'S', 15000);
        printf("blackholed catch-up stream closed after %" PRIu32 " ms\n", ms);
        assert(ms >= 4500 && ms < 8000);
    }
    assert(wait_named(sock_b, "done", "Y"));
    write_named(sock_b, "done", "B"); // back to A over the lossy path
    assert(wait_named(sock_a, "done", "B"));
    printf("catch-up of 8000 records through faults: %.2f s\n",
           (double)(wb_monotonic_ns() - start) / 1e9);
    stop_daemon(pid_a);
    stop_daemon(pid_b);
    sync_key = NULL;
    assert(kill(proxy, SIGTERM) == 0 && waitpid(proxy, NULL, 0) == proxy);
    uint8_t message[1 + sizeof(ProxyStats)];
    assert(read(report[0], message, sizeof message) == (ssize_t)sizeof message &&
           message[0] == 'Z');
    close(report[0]);
    ProxyStats stats;
    memcpy(&stats, message + 1, sizeof stats);
    printf("proxy: %" PRIu32 " datagrams passed, %" PRIu32 " dropped, %" PRIu32
           " duplicated, %" PRIu32 " corrupted, %" PRIu32 " reordered; %" PRIu32
           " TCP streams\n",
           stats.passed, stats.dropped, stats.duplicated, stats.corrupted,
           stats.delayed, stats.connections);
    assert(stats.dropped && stats.duplicated && stats.corrupted &&
           stats.delayed && stats.connections >= 4);

    {
        SfWal w;
        static SfIndex idx;
        assert(sf_wal_open(&w, wal_b, false, false) && sf_index_load(&idx, &w));
        origins[1] = idx.self;
        assert(sf_index_vv(&idx, origins[0]) == 8001);
        assert(sf_wal_close(&w));
    }
    static char names[50][8];
    const char *keys[51];
    for (unsigned i = 0; i < 50; i++) {
        snprintf(names[i], sizeof names[i], "/n%u", i);
        keys[i] = names[i];
    }
    keys[50] = "/done";
    expect_same(wal_a, wal_b, origins, 2, keys, 51);
    // Two runs each, and each saw the other's second epoch.
    const char *wals[2] = {wal_a, wal_b};
    uint32_t own[2], seen[2];
    for (unsigned i = 0; i < 2; i++) {
        snprintf(epoch, sizeof epoch, "%s.epoch", wals[i]);
        read_epochs(epoch, i ? 601 : 602, &own[i], &seen[i]);
        assert(unlink(epoch) == 0 && unlink(wals[i]) == 0);
    }
    assert(own[0] == seen[1] && own[1] == seen[0]);
}

// A multi-fragment record over UDP only (no TCP catch-up) at the default
// fault-proxy rates: per-fragment resend must keep four 64 KiB values moving
// without falling back to whole-record retries.
static void test_fragment_faults(const char *key_path)
{
    char wal_a[48], wal_b[48], sock_a[56], sock_b[56];
    temp_name(wal_a, sizeof wal_a, "ga");
    temp_name(wal_b, sizeof wal_b, "gb");
    snprintf(sock_a, sizeof sock_a, "%s.sock", wal_a);
    snprintf(sock_b, sizeof sock_b, "%s.sock", wal_b);
    static SfWal w;
    static SfIndex idx;
    static uint8_t value[SF_WAL_VALUE_MAX];
    assert(sf_wal_open(&w, wal_a, true, true) && sf_index_load(&idx, &w) &&
           sf_index_ensure_self(&idx, &w));
    for (unsigned i = 0; i < 4; i++) {
        char key[16];
        int n = snprintf(key, sizeof key, "p/big%u", i);
        memset(value, (int)(i * 31 + 7), sizeof value);
        assert(sf_index_commit(&idx, &w, SF_WAL_PUT, (const uint8_t *)key,
                               (size_t)n, value, sizeof value, NULL));
    }
    assert(sf_index_write(&idx, &w, "/done", 0, "Y", 1, NULL));
    assert(sf_wal_close(&w));

    uint16_t ports[4];
    for (unsigned i = 0; i < 4; i++) {
        bool fresh;
        do {
            ports[i] = free_port();
            fresh = true;
            for (unsigned j = 0; j < i; j++)
                fresh = fresh && ports[j] != ports[i];
        } while (!fresh);
    }
    uint16_t port_a = ports[0], port_b = ports[1], face_a = ports[2],
             face_b = ports[3];
    int plan[4] = {PLAN_PASS, PLAN_PASS, PLAN_PASS, PLAN_PASS};
    int report[2];
    assert(pipe(report) == 0);
    fflush(NULL);
#ifdef _WIN32
    static char numbers[8][16];
    char *again[11] = {"test_daemon", "--proxy"};
    const int values[8] = {face_a,  face_b,  port_a,  port_b,
                           plan[0], plan[1], plan[2], plan[3]};
    for (unsigned i = 0; i < 8; i++) {
        snprintf(numbers[i], sizeof numbers[i], "%d", values[i]);
        again[2 + i] = numbers[i];
    }
    pid_t proxy = os_spawn(os_self(), again, -1, report[1], -1);
    assert(proxy >= 0);
#else
    pid_t proxy = fork();
    assert(proxy >= 0);
    if (!proxy) {
        die_with_parent();
        close(report[0]);
        proxy_run(face_a, face_b, port_a, port_b, plan, 4, report[1]);
    }
#endif
    close(report[1]);
    sync_key = key_path;
    pid_t pid_b = spawn_daemon(wal_b, sock_b, port_b, face_a, 602, 601);
    close(connect_retry(sock_b));
    pid_t pid_a = spawn_daemon(wal_a, sock_a, port_a, face_b, 601, 602);
    close(connect_retry(sock_a));
    uint64_t start = wb_monotonic_ns();
    bool done = false;
    // No time bound: slow CI timers stretch every 2.5 ms slot, and test_sync
    // checks the per-fragment resend itself.
    while (!done && wb_monotonic_ns() - start < UINT64_C(30000000000)) {
        done = read_named(sock_b, "done", "Y", 1);
        if (!done)
            sleep_ms(10);
    }
    double seconds = (double)(wb_monotonic_ns() - start) / 1e9;
    assert(done);
    printf("4x64 KiB UDP sync through faults: %.2f s\n", seconds);
    stop_daemon(pid_a);
    stop_daemon(pid_b);
    sync_key = NULL;
    assert(kill(proxy, SIGTERM) == 0 && waitpid(proxy, NULL, 0) == proxy);
    uint8_t message[1 + sizeof(ProxyStats)];
    assert(read(report[0], message, sizeof message) == (ssize_t)sizeof message &&
           message[0] == 'Z');
    close(report[0]);
    ProxyStats stats;
    memcpy(&stats, message + 1, sizeof stats);
    assert(!stats.connections); // UDP only: TCP catch-up never opened a stream
    assert(stats.dropped && stats.corrupted);

    assert(sf_wal_open(&w, wal_b, false, false) && sf_index_load(&idx, &w));
    for (unsigned i = 0; i < 4; i++) {
        const uint8_t *got = NULL;
        size_t got_len = 0;
        char path[16];
        snprintf(path, sizeof path, "/big%u", i);
        assert(sf_index_lookup(&idx, path, &got, &got_len));
        assert(got_len == sizeof value);
        for (size_t at = 0; at < got_len; at++)
            assert(got[at] == (uint8_t)(i * 31 + 7));
    }
    assert(sf_wal_close(&w) && unlink(wal_a) == 0 && unlink(wal_b) == 0);
    char epoch[64];
    snprintf(epoch, sizeof epoch, "%s.epoch", wal_a);
    assert(unlink(epoch) == 0);
    snprintf(epoch, sizeof epoch, "%s.epoch", wal_b);
    assert(unlink(epoch) == 0);
    (void)unlink(sock_a);
    (void)unlink(sock_b);
}

static unsigned count_lines(const char *path, const char *needle)
{
    char line[256];
    unsigned count = 0;
    FILE *file = fopen(path, "r");
    assert(file);
    while (fgets(line, sizeof line, file))
        count += strstr(line, needle) != NULL;
    fclose(file);
    return count;
}

static void be32(uint8_t *p, uint32_t value)
{
    for (unsigned i = 0; i < 4; i++)
        p[i] = (uint8_t)(value >> (24 - 8 * i));
}

static void be64(uint8_t *p, uint64_t value)
{
    for (unsigned i = 0; i < 8; i++)
        p[i] = (uint8_t)(value >> (56 - 8 * i));
}

static uint64_t get_be64(const uint8_t *p)
{
    uint64_t value = 0;
    for (unsigned i = 0; i < 8; i++)
        value = value << 8 | p[i];
    return value;
}

static void fake_send(int fd, uint16_t port, uint32_t session, uint32_t seq,
                      const uint8_t *payload, size_t len)
{
    uint8_t packet[1400];
    assert(len <= sizeof packet - 16);
    memcpy(packet, "WB", 2);
    packet[2] = 2;
    packet[3] = 1; // WB_DATA
    be32(packet + 4, seq);
    be32(packet + 8, 0);
    be32(packet + 12, session);
    memcpy(packet + 16, payload, len);
    struct sockaddr_in to;
    memset(&to, 0, sizeof to);
    to.sin_family = AF_INET;
    to.sin_addr.s_addr = htonl(UINT32_C(0x7f000001));
    to.sin_port = htons(port);
    assert(sendto(fd, packet, 16 + len, 0, (const struct sockaddr *)&to,
                  sizeof to) == (ssize_t)(16 + len));
}

static size_t fake_heartbeat(uint8_t *payload, uint64_t run, uint32_t format)
{
    payload[0] = 'S';
    payload[1] = 'H';
    be64(payload + 2, 0);
    size_t at = 11;
    unsigned count = 0;
    // Run id first, then the FM entry: older nodes read only the first
    // origin-0 entry and skip the rest.
    be32(payload + at, 0);
    be64(payload + at + 4, run);
    be64(payload + at + 12, 0);
    at += 20;
    count++;
    be32(payload + at, 0);
    payload[at + 4] = 'F';
    payload[at + 5] = 'M';
    payload[at + 6] = payload[at + 7] = 0;
    be32(payload + at + 8, format);
    be64(payload + at + 12, 0);
    at += 20;
    count++;
    payload[10] = (uint8_t)count;
    return at;
}

static size_t fake_record_frame(uint8_t *payload, unsigned version)
{
    uint8_t record[48];
    memset(record, 0, sizeof record);
    memcpy(record, "SFW1", 4);
    record[4] = (uint8_t)version;
    record[5] = SF_WAL_PUT;
    be64(record + 8, 1);
    be32(record + 16, 1);
    be32(record + 20, 0);
    payload[0] = 'S';
    payload[1] = 'S';
    payload[2] = 1;
    payload[3] = 0;
    be64(payload + 4, 1);
    be32(payload + 12, sizeof record);
    payload[16] = payload[17] = 0;
    payload[18] = 0;
    payload[19] = 1;
    memcpy(payload + 20, record, sizeof record);
    return 20 + sizeof record;
}

// --conflicts lists derived conflict heads, including one hidden by a real
// path of the same name.
static void test_conflicts_cli(void)
{
    char wal[48], peer[48];
    temp_name(wal, sizeof wal, "cf");
    temp_name(peer, sizeof peer, "cfp");
    SfWal w, pw;
    static SfIndex idx, pidx;
    assert(sf_wal_open(&w, wal, true, true) && sf_index_load(&idx, &w));
    assert(sf_wal_open(&pw, peer, true, true) && sf_index_load(&pidx, &pw));
    assert(sf_index_write(&idx, &w, "/report.txt", 0, "shown", 5, NULL));
    assert(sf_index_write(&pidx, &pw, "/report.txt", 0, "other", 5, NULL));
    static uint8_t record[SF_WAL_RECORD_MAX];
    size_t rlen = 0;
    assert(sf_wal_read(&pw, pw.next_seq - 1, record, sizeof record, &rlen));
    assert(sf_index_commit_remote(&idx, &w, record, rlen) ==
           SF_INDEX_REMOTE_APPLIED);
    assert(sf_wal_close(&pw) && unlink(peer) == 0);
    SfIndexEntry entries[4];
    size_t count = 0;
    assert(sf_index_list(&idx, "/", entries, 4, &count));
    char derived[256] = "";
    for (size_t i = 0; i < count; i++)
        if (entries[i].name_len > 14 &&
            contains_text(entries[i].name, entries[i].name_len,
                          ".sync-conflict-")) {
            assert(entries[i].name_len < sizeof derived);
            memcpy(derived, entries[i].name, entries[i].name_len);
            derived[entries[i].name_len] = 0;
        }
    assert(derived[0]);
    // A real file with the same name hides the derived one.
    char key[300];
    snprintf(key, sizeof key, "p/%s", derived);
    assert(sf_index_commit(&idx, &w, SF_WAL_PUT, (const uint8_t *)key,
                           strlen(key), (const uint8_t *)"real", 4, NULL) &&
           sf_wal_sync(&w));
    assert(sf_index_conflicts(&idx, (SfConflictFn)0, NULL) == false);
    assert(sf_wal_close(&w));
    char cmd[160], line[512];
    snprintf(cmd, sizeof cmd, SEMFSD " --wal %s --conflicts", wal);
    FILE *out = popen(cmd, "r");
    assert(out);
    bool listed = false;
    while (fgets(line, sizeof line, out))
        if (strstr(line, derived) && strstr(line, "hidden") &&
            strstr(line, "from /report.txt"))
            listed = true;
    assert(pclose(out) == 0 && listed);
    assert(unlink(wal) == 0);
}

static uint8_t large_pattern(uint64_t pos)
{
    return (uint8_t)((pos / SF_CHUNK_SIZE) * 17 + (pos % SF_CHUNK_SIZE) * 3);
}

static void seed_large_file(const char *wal_path, uint64_t size)
{
    SfWal w;
    static SfIndex idx;
    assert(sf_wal_open(&w, wal_path, true, true) && sf_index_load(&idx, &w));
    static uint8_t buf[SF_CHUNK_SIZE];
    for (uint64_t at = 0; at < size; at += SF_CHUNK_SIZE) {
        size_t len = size - at < SF_CHUNK_SIZE ? (size_t)(size - at)
                                               : SF_CHUNK_SIZE;
        for (size_t i = 0; i < len; i++)
            buf[i] = large_pattern(at + i);
        assert(sf_index_stage_write(&idx, &w, "/big", at, buf, len));
    }
    assert(sf_index_session_commit(&idx, &w, "/big"));
    assert(sf_wal_close(&w));
}

static bool large_prefix_ready(const char *sock, uint64_t size)
{
    int fd = connect_once(sock);
    if (fd < 0)
        return false;
    size_t pos = frame_begin(SF_P9_TVERSION, SF_P9_NOTAG);
    w32(&pos, 8192);
    wstr(&pos, "9P2000");
    if (response[4] != SF_P9_RVERSION) {
        /* version exchange below */
    }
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
    if (response[4] != SF_P9_RATTACH || !client_walk(fd, 1, 2, "big", 0, 2) ||
        !client_open(fd, 2, 0, 3)) {
        close(fd);
        return false;
    }
    const uint8_t *data = NULL;
    size_t len = 0;
    (void)size;
    bool ok = client_read(fd, 2, 32, &data, &len, 4) && len > 0 &&
              data[0] == large_pattern(0) &&
              data[len - 1] == large_pattern(len - 1);
    close(fd);
    return ok;
}

static void hash_large_file(const char *wal_path, uint8_t out[32])
{
    SfWal w;
    static SfIndex idx;
    assert(sf_wal_open(&w, wal_path, false, false) &&
           sf_index_load(&idx, &w));
    uint64_t size = 0;
    assert(sf_index_size(&idx, "/big", &size));
    SfSha256 sha;
    sf_sha256_init(&sha);
    uint8_t buf[SF_CHUNK_SIZE];
    for (uint64_t at = 0; at < size; at += SF_CHUNK_SIZE) {
        size_t want = size - at < SF_CHUNK_SIZE ? (size_t)(size - at)
                                                : SF_CHUNK_SIZE;
        size_t got = 0;
        assert(sf_index_read(&idx, "/big", at, buf, want, &got) ==
                   SF_INDEX_READ_OK &&
               got == want);
        sf_sha256_update(&sha, buf, want);
    }
    sf_sha256_final(&sha, out);
    assert(sf_wal_close(&w));
}

// A large file over sync: chunk/page records and the final commit reach the
// peer in order; both WALs hold the same SHA-256. With no key, wirebus only.
static void test_large_sync(uint64_t size, const char *key_path)
{
    char wal_a[48], wal_b[48], sock_a[64], sock_b[64];
    temp_name(wal_a, sizeof wal_a, "la");
    temp_name(wal_b, sizeof wal_b, "lb");
    snprintf(sock_a, sizeof sock_a, "%s.sock", wal_a);
    snprintf(sock_b, sizeof sock_b, "%s.sock", wal_b);
    seed_large_file(wal_a, size);
    uint16_t port_a = free_port(), port_b = free_port();
    while (port_b == port_a)
        port_b = free_port();
    const char *saved_key = sync_key;
    sync_key = key_path;
    pid_t pid_b = spawn_daemon(wal_b, sock_b, port_b, port_a, 402, 401);
    int ready = connect_retry(sock_b);
    close(ready);
    pid_t pid_a = spawn_daemon(wal_a, sock_a, port_a, port_b, 401, 402);
    ready = connect_retry(sock_a);
    close(ready);
    bool synced = false;
    unsigned limit = key_path ? 12000 : 1000;
    for (unsigned tries = 0; tries < limit && !synced; tries++) {
        synced = large_prefix_ready(sock_b, size);
        if (!synced)
            sleep_ms(10);
    }
    assert(synced);
    stop_daemon(pid_a);
    stop_daemon(pid_b);
    sync_key = saved_key;
    uint8_t ha[32], hb[32], want[32];
    hash_large_file(wal_a, ha);
    hash_large_file(wal_b, hb);
    SfSha256 sha;
    sf_sha256_init(&sha);
    uint8_t buf[SF_CHUNK_SIZE];
    for (uint64_t at = 0; at < size; at += SF_CHUNK_SIZE) {
        size_t len = size - at < SF_CHUNK_SIZE ? (size_t)(size - at)
                                               : SF_CHUNK_SIZE;
        for (size_t i = 0; i < len; i++)
            buf[i] = large_pattern(at + i);
        sf_sha256_update(&sha, buf, len);
    }
    sf_sha256_final(&sha, want);
    assert(!memcmp(ha, hb, 32) && !memcmp(ha, want, 32));
    assert(unlink(wal_a) == 0 && unlink(wal_b) == 0);
    char ep[80];
    snprintf(ep, sizeof ep, "%s.epoch", wal_a);
    (void)unlink(ep);
    snprintf(ep, sizeof ep, "%s.epoch", wal_b);
    (void)unlink(ep);
    (void)unlink(sock_a);
    (void)unlink(sock_b);
}

// A fake peer (raw wirebus DATA packets): the daemon sends FM = format in its
// heartbeats; a peer with another format gets one log line per run and no
// record of its log is merged. An unparseable record is logged once per link.
static void test_format_handshake(void)
{
    for (unsigned phase = 0; phase < 2; phase++) {
        char wal[48], sock[56], log[56];
        temp_name(wal, sizeof wal, phase ? "fh2" : "fh");
        snprintf(log, sizeof log, "%s.log", wal);
        snprintf(sock, sizeof sock, "%s.sock", wal);
        uint16_t own = free_port(), peer_port = free_port();
        while (peer_port == own)
            peer_port = free_port();
        int fake = socket(AF_INET, SOCK_DGRAM, 0);
        assert(fake >= 0);
        struct sockaddr_in address;
        memset(&address, 0, sizeof address);
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(UINT32_C(0x7f000001));
        address.sin_port = htons(peer_port);
        assert(bind(fake, (const struct sockaddr *)&address,
                    sizeof address) == 0);
        char own_text[16], peer_text[32];
        snprintf(own_text, sizeof own_text, "%u", own);
        snprintf(peer_text, sizeof peer_text, "127.0.0.1:%u", peer_port);
        char *args[] = {"semfsd", "--wal", wal, "--socket", sock,
                        "--sync-port", own_text, "--sync-session", "100",
                        "--sync-peer", peer_text, "--sync-peer-session",
                        "200", NULL};
        pid_t pid = spawn_args(args, log);
        int fd = connect_retry(sock);
        close(fd);

        // Our heartbeat carries the run id first and FM = this node's format.
        uint8_t packet[1400];
        bool seen = false;
        for (unsigned tries = 0; tries < 200 && !seen; tries++) {
            struct pollfd p = {fake, POLLIN, 0};
            if (poll(&p, 1, 10) <= 0)
                continue;
            ssize_t got = recv(fake, packet, sizeof packet, 0);
            if (got < 16 + 31 || packet[0] != 'W' || packet[1] != 'B' ||
                packet[2] != 2 || packet[3] != 1 ||
                memcmp(packet + 16, "SH", 2))
                continue;
            const uint8_t *h = packet + 16;
            size_t hlen = (size_t)got - 16;
            assert(hlen == 11 + (size_t)h[10] * 20);
            unsigned at = 11;
            uint64_t run = 0;
            bool run_seen = false, fm_seen = false;
            for (unsigned i = 0; i < h[10]; i++, at += 20) {
                bool zero_origin = !h[at] && !h[at + 1] && !h[at + 2] &&
                                   !h[at + 3];
                if (!zero_origin)
                    continue;
                if (!run_seen) {
                    run = get_be64(h + at + 4);
                    run_seen = true;
                } else if (h[at + 4] == 'F' && h[at + 5] == 'M' &&
                           !h[at + 6] && !h[at + 7]) {
                    uint32_t format = (uint32_t)(get_be64(h + at + 8) >> 32);
                    assert(format == SF_WAL_FORMAT);
                    fm_seen = true;
                }
            }
            assert(run && fm_seen);
            seen = true;
        }
        assert(seen);

        uint8_t payload[128];
        size_t len = 0;
        if (phase == 0) {
            // Back to back: wirebus batches arrivals under T/2 and plays them
            // in order; spacing them by sleeps would make them late and drop.
            len = fake_heartbeat(payload, 0x1234, SF_WAL_FORMAT);
            fake_send(fake, own, 200, 1, payload, len);
            // A version the node does not parse: one log line, nothing merged.
            len = fake_record_frame(payload, SF_WAL_FORMAT + 1);
            fake_send(fake, own, 200, 2, payload, len);
            fake_send(fake, own, 200, 3, payload, len);
            sleep_ms(150);
            char needle[64];
            snprintf(needle, sizeof needle, "(version %u)",
                     (unsigned)(SF_WAL_FORMAT + 1));
            assert(count_lines(log, "unparseable record") == 1);
            assert(count_lines(log, needle) == 1);
        } else {
            uint32_t wrong = SF_WAL_FORMAT == 2 ? 3 : 2;
            char needle[96];
            snprintf(needle, sizeof needle,
                     "uses WAL format %" PRIu32 ", this node %u: not syncing",
                     wrong, (unsigned)SF_WAL_FORMAT);
            len = fake_heartbeat(payload, 0x1234, wrong);
            fake_send(fake, own, 200, 1, payload, len);
            fake_send(fake, own, 200, 2, payload, len);
            len = fake_heartbeat(payload, 0x5678, wrong); // new run: logs again
            fake_send(fake, own, 200, 3, payload, len);
            // A record offered by the mismatched peer is still refused.
            len = fake_record_frame(payload, 2);
            fake_send(fake, own, 200, 4, payload, len);
            sleep_ms(150);
            assert(count_lines(log, needle) == 2);
        }
        close(fake);
        stop_daemon(pid);
        // Nothing from the fake peer reached the WAL: only IDENT (if any).
        SfWal w;
        assert(sf_wal_open(&w, wal, false, false));
        uint64_t records = w.next_seq - 1;
        assert(records <= 1);
        assert(sf_wal_close(&w));
        assert(unlink(wal) == 0 && unlink(log) == 0);
        (void)unlink(sock);
        char epoch[80];
        snprintf(epoch, sizeof epoch, "%s.epoch", wal);
        (void)unlink(epoch);
    }
}

// A node started with the wrong key gets nothing (every packet and the TCP
// hello fail verification) until it restarts with the right one. Then: two
// nodes whose data together exceed the index (4096 live entries). The
// receiver rejects the first record that does not fit, logs it once, and
// that link stops there (fail-closed). Neither daemon crashes and both
// WALs still replay.
static void test_capacity(const char *key_path)
{
    // gcc sizes wal[i] as the whole array in -Wformat-truncation.
    char wal[2][48], sock[2][sizeof wal + 5], log[2][sizeof wal + 4];
    uint32_t origin[2];
    unsigned files[2] = {2500, 2000};
    uint16_t port[2] = {free_port(), 0};
    do
        port[1] = free_port();
    while (port[1] == port[0]);
    for (unsigned i = 0; i < 2; i++) {
        temp_name(wal[i], sizeof wal[i], i ? "cpb" : "cpa");
        snprintf(sock[i], sizeof sock[i], "%s.sock", wal[i]);
        snprintf(log[i], sizeof log[i], "%s.log", wal[i]);
        SfWal w;
        static SfIndex idx;
        assert(sf_wal_open(&w, wal[i], true, true) && sf_index_load(&idx, &w) &&
               sf_index_ensure_self(&idx, &w));
        origin[i] = idx.self;
        char key[16];
        for (unsigned f = 0; f < files[i]; f++) {
            int n = snprintf(key, sizeof key, "p/%c%u", i ? 'b' : 'a', f);
            assert(sf_index_commit(&idx, &w, SF_WAL_PUT, (const uint8_t *)key,
                                   (size_t)n, (const uint8_t *)"12345678", 8,
                                   NULL));
        }
        assert(sf_wal_close(&w));
    }
    char wrong_key[48];
    temp_name(wrong_key, sizeof wrong_key, "cpkey");
    uint8_t other[32];
    memset(other, 0x33, sizeof other);
    write_file(wrong_key, other, sizeof other, 0600);
    pid_t pid[2];
    static char text[2][5][24];
    uint64_t index_cap = (uint64_t)4096 * sizeof(SfIndexSlot) +
                         (uint64_t)8192 * sizeof(uint32_t) + 65536 +
                         (uint64_t)4096 * 2 * sizeof(SfHead) +
                         (uint64_t)8192 * sizeof(uint64_t);
    char *args[2][18];
    for (unsigned i = 0; i < 2; i++) {
        snprintf(text[i][0], 24, "%u", port[i]);
        snprintf(text[i][1], 24, "127.0.0.1:%u", port[1 - i]);
        snprintf(text[i][2], 24, "%u", 701 + i);
        snprintf(text[i][3], 24, "%u", 702 - i);
        snprintf(text[i][4], 24, "%llu", (unsigned long long)index_cap);
        char *list[] = {"semfsd", "--wal", wal[i], "--socket", sock[i],
                        "--sync-port", text[i][0], "--sync-peer", text[i][1],
                        "--sync-session", text[i][2], "--sync-peer-session",
                        text[i][3], "--index-mem", text[i][4], "--sync-key",
                        i ? wrong_key : (char *)key_path, NULL};
        memcpy(args[i], list, sizeof list);
        pid[i] = spawn_args(args[i], log[i]);
    }
    close(connect_retry(sock[1]));
    sleep_ms(500); // with the same key the first records take ~10 ms
    assert(!read_named(sock[1], "a0", "12345678", 8));
    assert(!read_named(sock[0], "b0", "12345678", 8));
    stop_daemon(pid[1]);
    args[1][16] = (char *)key_path;
    pid[1] = spawn_args(args[1], log[1]);
    assert(wait_named(sock[1], "a0", "12345678"));
    assert(wait_named(sock[0], "b0", "12345678"));
    for (unsigned i = 0; i < 2; i++) { // until both links hit the limit
        unsigned tries = 0;
        while (!count_lines(log[i], "rejected record") && tries++ < 1000)
            sleep_ms(10);
    }
    sleep_ms(500); // the stalled links keep retrying meanwhile
    for (unsigned i = 0; i < 2; i++)
        stop_daemon(pid[i]);
    assert(unlink(wrong_key) == 0);
    for (unsigned i = 0; i < 2; i++) {
        SfWal w;
        static SfIndex idx;
        assert(sf_wal_open(&w, wal[i], false, false) && sf_index_load(&idx, &w));
        uint64_t own = sf_index_vv(&idx, origin[i]);
        uint64_t got = sf_index_vv(&idx, origin[1 - i]);
        assert(own == files[i] && got < files[1 - i]);
        assert(idx.entry_count == 4096);
        printf("node %c full: %u live entries, %" PRIu64 " of the peer's %u "
               "records merged\n",
               'a' + i, (unsigned)idx.entry_count, got, files[1 - i]);
        assert(sf_wal_close(&w));
        // The stalled link retries every 20 ms; it is logged once.
        assert(count_lines(log[i], "rejected record") == 1);
        char epoch[sizeof wal + 6];
        snprintf(epoch, sizeof epoch, "%s.epoch", wal[i]);
        assert(unlink(epoch) == 0 && unlink(log[i]) == 0 &&
               unlink(wal[i]) == 0);
    }
}

// Fresh WAL with files /<c>0 .. /<c>(count - 1), each holding its own name.
static uint32_t seed_files(const char *path, char c, unsigned count)
{
    SfWal w;
    static SfIndex idx;
    assert(sf_wal_open(&w, path, true, true) && sf_index_load(&idx, &w) &&
           sf_index_ensure_self(&idx, &w));
    char key[16];
    for (unsigned i = 0; i < count; i++) {
        int n = snprintf(key, sizeof key, "p/%c%u", c, i);
        assert(sf_index_commit(&idx, &w, SF_WAL_PUT, (const uint8_t *)key,
                               (size_t)n, (const uint8_t *)key + 2,
                               (size_t)n - 2, NULL));
    }
    assert(sf_index_vv(&idx, idx.self) == count && sf_wal_close(&w));
    return idx.self;
}

typedef struct {
    uint32_t origin;
    uint64_t dots;
} DotCount;

static bool count_dots(void *ctx, unsigned op, uint64_t seq, unsigned version,
                       const SfStamp *stamp, const uint8_t *key,
                       size_t key_len, const uint8_t *value, size_t value_len,
                       uint64_t offset, uint32_t record_len)
{
    DotCount *count = ctx;
    (void)op, (void)seq, (void)version, (void)key, (void)key_len, (void)value,
        (void)value_len, (void)offset, (void)record_len;
    count->dots += stamp && stamp->origin == count->origin && stamp->oseq;
    return true;
}

// Every dot of each origin is in the WAL exactly once: none applied twice.
static void expect_dots_once(const char *path, const uint32_t *origins,
                             unsigned count)
{
    SfWal w;
    static SfIndex idx;
    assert(sf_wal_open(&w, path, false, false) && sf_index_load(&idx, &w));
    for (unsigned i = 0; i < count; i++) {
        DotCount dots = {origins[i], 0};
        assert(sf_wal_scan(&w, count_dots, &dots));
        assert(dots.dots == sf_index_vv(&idx, origins[i]) && dots.dots);
    }
    assert(sf_wal_close(&w));
}

static void remove_node(const char *wal, bool keyed)
{
    char epoch[64];
    snprintf(epoch, sizeof epoch, "%s.epoch", wal);
    assert(unlink(wal) == 0 && (!keyed || unlink(epoch) == 0));
}

// Without a key, B restarts with another, longer WAL after its old wirebus
// stream timed out at A. A heard B's run id and read B's old log to its end,
// so it skips as many new records and refuses the next (a gap in origin n).
// B sends its new run id only when idle, so A must read B again on its own.
static void test_peer_longer(void)
{
    char wal_a[48], wal_b[48], wal_n[48], sock_a[56], sock_b[56];
    temp_name(wal_a, sizeof wal_a, "ra");
    temp_name(wal_b, sizeof wal_b, "rb");
    temp_name(wal_n, sizeof wal_n, "rn");
    snprintf(sock_a, sizeof sock_a, "%s.sock", wal_a);
    snprintf(sock_b, sizeof sock_b, "%s.sock", wal_b);
    uint32_t origins[3] = {seed_files(wal_a, 'a', 10),
                           seed_files(wal_b, 'b', 20),
                           seed_files(wal_n, 'n', 1200)};
    uint16_t port_a = free_port(), port_b = free_port();
    while (port_b == port_a)
        port_b = free_port();
    pid_t pid_a = spawn_daemon(wal_a, sock_a, port_a, port_b, 801, 802);
    pid_t pid_b = spawn_daemon(wal_b, sock_b, port_b, port_a, 802, 801);
    assert(wait_named(sock_a, "b19", "b19"));
    assert(wait_named(sock_b, "a9", "a9"));
    sleep_ms(500); // B idles: A learns its run id
    stop_daemon(pid_b);
    sleep_ms(1500); // A's wirebus stream from B expires
    pid_b = spawn_daemon(wal_n, sock_b, port_b, port_a, 802, 801);
    assert(wait_named(sock_a, "n1199", "n1199"));
    stop_daemon(pid_a);
    stop_daemon(pid_b);
    const char *keys[] = {"/a0", "/a9", "/b0", "/b19", "/n0", "/n1199"};
    expect_same(wal_a, wal_n, origins, 3, keys, 6);
    expect_dots_once(wal_a, origins, 3);
    remove_node(wal_a, false);
    remove_node(wal_b, false);
    remove_node(wal_n, false);
}

// B restarts under the same session with another, shorter WAL file: A had
// merged B's old log past where the new one ends, and over 1000 records
// ahead, so with a key the new log comes over TCP. Then B restarts with that
// same WAL. After each restart A must hold all of B's log and B's new writes,
// and no dot may be applied twice. The new WAL brings a new epoch file, yet
// B's epoch must still rise: the keys are per session, not per WAL.
static void test_peer_restart(const char *key_path)
{
    char wal_a[48], wal_b[48], wal_n[48], sock_a[56], sock_b[56];
    temp_name(wal_a, sizeof wal_a, "ra");
    temp_name(wal_b, sizeof wal_b, "rb");
    temp_name(wal_n, sizeof wal_n, "rn");
    snprintf(sock_a, sizeof sock_a, "%s.sock", wal_a);
    snprintf(sock_b, sizeof sock_b, "%s.sock", wal_b);
    uint32_t origins[3] = {seed_files(wal_a, 'a', 10),
                           seed_files(wal_b, 'b', 2200),
                           seed_files(wal_n, 'n', 1200)};
    uint16_t port_a = free_port(), port_b = free_port();
    while (port_b == port_a)
        port_b = free_port();
    sync_key = key_path;
    pid_t pid_a = spawn_daemon(wal_a, sock_a, port_a, port_b, 801, 802);
    pid_t pid_b = spawn_daemon(wal_b, sock_b, port_b, port_a, 802, 801);
    assert(wait_named(sock_a, "b2199", "b2199"));
    assert(wait_named(sock_b, "a9", "a9"));
    stop_daemon(pid_b);
    pid_b = spawn_daemon(wal_n, sock_b, port_b, port_a, 802, 801);
    write_named(sock_b, "n0", "new1");
    assert(wait_named(sock_a, "n1199", "n1199"));
    assert(wait_named(sock_a, "n0", "new1"));
    stop_daemon(pid_b);
    char path[64];
    uint32_t first = 0, second = 0, own = 0, seen = 0;
    if (key_path) { // a fresh epoch file, and still a higher epoch
        snprintf(path, sizeof path, "%s.epoch", wal_b);
        read_epochs(path, 801, &first, &seen);
        snprintf(path, sizeof path, "%s.epoch", wal_n);
        read_epochs(path, 801, &second, &seen);
        assert(second > first);
    }
    pid_b = spawn_daemon(wal_n, sock_b, port_b, port_a, 802, 801);
    write_named(sock_b, "n1", "new2");
    assert(wait_named(sock_a, "n1", "new2"));
    assert(wait_named(sock_b, "b2199", "b2199"));
    stop_daemon(pid_a);
    stop_daemon(pid_b);
    sync_key = NULL;
    const char *keys[] = {"/a0", "/a9", "/b0", "/b2199", "/n0", "/n1",
                          "/n2", "/n1199"};
    expect_same(wal_a, wal_n, origins, 3, keys, 8);
    expect_dots_once(wal_a, origins, 3);
    expect_dots_once(wal_n, origins, 3);
    if (key_path) { // A keeps B's latest epoch
        uint32_t last = 0;
        snprintf(path, sizeof path, "%s.epoch", wal_n);
        read_epochs(path, 801, &last, &seen);
        snprintf(path, sizeof path, "%s.epoch", wal_a);
        read_epochs(path, 802, &own, &seen);
        assert(last > second && seen == last);
    }
    remove_node(wal_a, key_path);
    remove_node(wal_b, key_path);
    remove_node(wal_n, key_path);
}

// B comes back from an older copy of its own WAL: same origin, shorter log.
// Its next writes would reuse dots A already holds with other contents, and
// A would drop them as duplicates. Once A shows it holds more of B's writes,
// B must refuse local writes, and its WAL must gain no dot of its own.
static void test_restore_backup(void)
{
    char wal_a[48], wal_b[48], copy[48], sock_a[56], sock_b[56], log[56];
    static char bytes[1 << 16];
    temp_name(wal_a, sizeof wal_a, "sa");
    temp_name(wal_b, sizeof wal_b, "sb");
    temp_name(copy, sizeof copy, "sc");
    snprintf(sock_a, sizeof sock_a, "%s.sock", wal_a);
    snprintf(sock_b, sizeof sock_b, "%s.sock", wal_b);
    snprintf(log, sizeof log, "%s.log", wal_b);
    uint32_t origin_a = seed_files(wal_a, 'a', 5);
    uint32_t origin_b = seed_files(wal_b, 'b', 20);
    size_t len = read_file(wal_b, bytes, sizeof bytes);
    assert(len && len < sizeof bytes - 1);
    write_file(copy, bytes, len, 0600);
    uint16_t port_a = free_port(), port_b = free_port();
    while (port_b == port_a)
        port_b = free_port();
    pid_t pid_a = spawn_daemon(wal_a, sock_a, port_a, port_b, 901, 902);
    pid_t pid_b = spawn_daemon(wal_b, sock_b, port_b, port_a, 902, 901);
    write_named(sock_b, "b0", "later1");
    write_named(sock_b, "b1", "later2");
    assert(wait_named(sock_a, "b1", "later2"));
    assert(wait_named(sock_b, "a4", "a4"));
    stop_daemon(pid_b);
    assert(rename(copy, wal_b) == 0);
    char text[3][16];
    snprintf(text[0], sizeof text[0], "%u", port_b);
    snprintf(text[1], sizeof text[1], "127.0.0.1:%u", port_a);
    snprintf(text[2], sizeof text[2], "%u", 902);
    char *args[] = {"semfsd", "--wal", wal_b, "--socket", sock_b,
                    "--sync-port", text[0], "--sync-peer", text[1],
                    "--sync-session", text[2], "--sync-peer-session", "901",
                    NULL};
    pid_b = spawn_args(args, log);
    close(connect_retry(sock_b));
    for (unsigned tries = 0;
         !count_lines(log, "local writes are refused") && tries < 500; tries++)
        sleep_ms(10);
    assert(count_lines(log, "local writes are refused") == 1);
    int fd = connect_retry(sock_b);
    client_version(fd);
    client_attach(fd, 1);
    assert(client_walk(fd, 1, 2, "b2", 0, 2) && client_open(fd, 2, 1, 3));
    assert(!client_try_write(fd, 2, "reused", 4));
    close(fd);
    assert(read_named(sock_a, "b0", "later1", 6));
    assert(wait_named(sock_b, "a4", "a4")); // still merges other origins
    stop_daemon(pid_a);
    stop_daemon(pid_b);
    const char *wals[2] = {wal_a, wal_b};
    uint64_t expect[2] = {22, 20};
    for (unsigned i = 0; i < 2; i++) {
        SfWal w;
        static SfIndex idx;
        assert(sf_wal_open(&w, wals[i], false, false) &&
               sf_index_load(&idx, &w));
        assert(sf_index_vv(&idx, origin_b) == expect[i] &&
               sf_index_vv(&idx, origin_a) == 5);
        assert(sf_wal_close(&w));
    }
    assert(unlink(log) == 0);
    remove_node(wal_a, false);
    remove_node(wal_b, false);
}

int main(int argc, char **argv)
{
    if (argc == 10 && !strcmp(argv[1], "--proxy")) { // soak and test_faults
        int plan[4];
        for (unsigned i = 0; i < 4; i++)
            plan[i] = atoi(argv[6 + i]);
        proxy_run((uint16_t)atoi(argv[2]), (uint16_t)atoi(argv[3]),
                  (uint16_t)atoi(argv[4]), (uint16_t)atoi(argv[5]), plan, 4,
                  STDOUT_FILENO);
    }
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
    client_clunk(client_write_one, 2, 6);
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
    client_clunk(client_c, 2, 6);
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
    test_new_node_restart();
    test_nfs_fragments();
    test_startup();
    test_format_handshake();
    test_conflicts_cli();
    test_large_sync(150 * 1024, NULL);
    char key_path[] = "/tmp/semfsd-fkey-XXXXXX";
    int key_fd = mkstemp(key_path); // 0600
    uint8_t key[32];
    for (unsigned i = 0; i < sizeof key; i++)
        key[i] = (uint8_t)(i * 71 + 3);
    assert(key_fd >= 0 && write(key_fd, key, sizeof key) == (ssize_t)sizeof key &&
           close(key_fd) == 0);
    if (getenv("SEMFS_LARGE"))
        test_large_sync(UINT64_C(1) << 30, key_path);
    test_faults(key_path);
    test_fragment_faults(key_path);
    test_capacity(key_path);
    test_peer_restart(NULL);
    test_peer_restart(key_path);
    test_peer_longer();
    test_restore_backup();
    assert(unlink(key_path) == 0);
    puts("daemon tests passed");
    return 0;
}
