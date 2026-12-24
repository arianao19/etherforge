#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700 // glibc < 2.12 shows pread/mkstemp only with XSI
#include "auth.h"
#include "index.h"
#include "nfs.h"
#include "p9_server.h"
#include "p9.h"
#include "priv.h"
#include "sync.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include "os.h"
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#endif

#include "monotime.h"

#ifndef SF_DAEMON_CLIENTS
#define SF_DAEMON_CLIENTS 4
#endif
#ifndef SF_NFS_CLIENTS
#define SF_NFS_CLIENTS 4
#endif

typedef struct {
    const char *wal_path;
    const char *socket_path;
    int sync_port;
    uint32_t session;
    SfSyncPeer peers[SF_SYNC_PEERS_MAX];
    unsigned peer_count, peer_session_count;
    const char *key_path;
    const char *user;  // run as this user once the NFS port is bound
    int nfs_port;      // 0: no NFS listener
    bool status;       // ask the daemon at socket_path
    bool members;      // admin: list writers and exit
    bool compact;      // admin: drop data of overwritten writes
    bool reclaim;      // admin: compact at a verified cut, drop unreachable chunks
    uint8_t cut[32];   // admin: digest printed by --members
    bool conflicts;    // admin: list derived conflict heads
    uint32_t retire;   // admin: retire this writer and exit
    uint64_t index_mem; // index heap cap in bytes; 0: default
} Options;

typedef struct {
    int fd;
    bool used;
    SfP9Session session;
    uint8_t request[SF_P9_MAX_MSG];
    uint8_t response[SF_P9_MAX_MSG];
    size_t request_len, request_expected, response_len, response_sent;
} DaemonClient;

// One NFS connection: RPC record marking (RFC 5531 section 11) around
// sf_nfs_handle; fragments are joined into call.
typedef struct {
    int fd;
    bool used, last;
    uint8_t mark[4];
    size_t mark_len, call_len, reply_len, reply_sent;
    uint32_t frag_left;
    uint8_t call[SF_NFS_MAX_CALL];
    uint8_t reply[4 + SF_NFS_MAX_REPLY];
} NfsClient;

typedef struct {
    int listen_fd;
    const char *socket_path;
    SfWal wal;
    SfIndex index;
    SfSync sync;
    bool wal_failed; // logged once
    DaemonClient clients[SF_DAEMON_CLIENTS];
    int nfs_fd, nfs_udp; // nfs_udp: portmap only
    SfNfs nfs;
    NfsClient nfs_clients[SF_NFS_CLIENTS];
} Daemon;

static Daemon daemon_state;
static volatile sig_atomic_t stop_flag;

#ifdef _WIN32
// Ctrl+C, Ctrl+Break (kill sends it), closing the console, logoff and
// shutdown all stop the daemon cleanly. The handler runs on its own thread;
// returning would end the process at once for the last three, so it waits
// for main to finish (Windows ends it after a few seconds anyway).
static BOOL WINAPI handle_console(DWORD event)
{
    stop_flag = 1;
    if (event == CTRL_C_EVENT || event == CTRL_BREAK_EVENT)
        return TRUE;
    Sleep(INFINITE);
    return TRUE;
}

static void install_signals(void)
{
    SetConsoleCtrlHandler(handle_console, TRUE);
}
#else
static void handle_signal(int signal_number)
{
    (void)signal_number;
    stop_flag = 1;
}

static void install_signals(void)
{
    struct sigaction action;
    memset(&action, 0, sizeof action);
    action.sa_handler = handle_signal;
    sigemptyset(&action.sa_mask);
    sigaction(SIGINT, &action, NULL);
    sigaction(SIGTERM, &action, NULL);
    signal(SIGPIPE, SIG_IGN);
}
#endif

static bool parse_u32(const char *text, uint32_t *value)
{
    if (!text || !*text || !value)
        return false;
    uint64_t result = 0;
    for (; *text; text++) {
        if (*text < '0' || *text > '9')
            return false;
        result = result * 10 + (uint64_t)(*text - '0');
        if (result > UINT32_MAX)
            return false;
    }
    *value = (uint32_t)result;
    return true;
}

static bool parse_u64(const char *text, uint64_t *value)
{
    if (!text || !*text || !value)
        return false;
    uint64_t result = 0;
    for (; *text; text++) {
        if (*text < '0' || *text > '9')
            return false;
        uint64_t digit = (uint64_t)(*text - '0');
        if (result > (UINT64_MAX - digit) / 10)
            return false;
        result = result * 10 + digit;
    }
    *value = result;
    return true;
}

// HOST:PORT, [IPV6]:PORT or a hostname; resolved once at startup.
static bool parse_peer(const char *text, SfSyncPeer *peer)
{
    if (!text || !peer)
        return false;
    const char *colon = strrchr(text, ':');
    if (!colon || colon == text || !colon[1] || strlen(colon + 1) > 5)
        return false;
    char host[256];
    const char *start = text;
    size_t host_len = (size_t)(colon - text);
    if (text[0] == '[') {
        if (host_len < 3 || colon[-1] != ']')
            return false;
        start++;
        host_len -= 2;
    }
    if (host_len >= sizeof host)
        return false;
    memcpy(host, start, host_len);
    host[host_len] = 0;
    uint32_t port = 0;
    if (!parse_u32(colon + 1, &port) || !port || port > 65535)
        return false;
    struct addrinfo hints, *found = NULL;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_NUMERICSERV;
    if (getaddrinfo(host, colon + 1, &hints, &found) || !found) {
        fprintf(stderr, "semfsd: cannot find the address of %s\n", host);
        return false;
    }
    bool ok = (size_t)found->ai_addrlen <= sizeof peer->addr; // signed on Cygwin
    if (ok) {
        memcpy(&peer->addr, found->ai_addr, found->ai_addrlen);
        peer->addr_len = (socklen_t)found->ai_addrlen;
    }
    freeaddrinfo(found);
    return ok;
}

static bool option_value(int argc, char **argv, int *index,
                         const char **value)
{
    if (*index + 1 >= argc)
        return false;
    *value = argv[++(*index)];
    return true;
}

static bool load_config(const char *path, Options *options);

static bool parse_args(int argc, char **argv, Options *options)
{
    for (int i = 1; i < argc; i++) {
        const char *value = NULL;
        if (!strcmp(argv[i], "--help")) {
            puts("usage: semfsd -f CONFIG [--status]\n"
                 "       semfsd --wal PATH --socket PATH "
                 "[--sync-port PORT --sync-session ID "
                 "(--sync-peer HOST:PORT|[IPV6]:PORT --sync-peer-session ID)... "
                 "--sync-key FILE] [--nfs-port PORT] [--user NAME]\n"
                 "       semfsd --socket PATH --status       (daemon running)\n"
                 "       semfsd --wal PATH --members         (daemon stopped)\n"
                 "       semfsd --wal PATH --retire ORIGIN   (daemon stopped)\n"
                 "       semfsd --wal PATH --compact         (daemon stopped)\n"
                 "       semfsd --wal PATH --reclaim CUT     (daemon stopped)\n"
                 "       semfsd --wal PATH --conflicts       (daemon stopped)\n"
                 "       [--index-mem BYTES]  index heap cap (default: 25% RAM, "
"min 64 MiB, max 1 GiB on 32-bit)");
            exit(0);
        } else if (!strcmp(argv[i], "-f")) {
            if (!option_value(argc, argv, &i, &value) ||
                !load_config(value, options))
                return false;
        } else if (!strcmp(argv[i], "--status")) {
            options->status = true;
        } else if (!strcmp(argv[i], "--wal")) {
            if (!option_value(argc, argv, &i, &options->wal_path))
                return false;
        } else if (!strcmp(argv[i], "--socket")) {
            if (!option_value(argc, argv, &i, &options->socket_path))
                return false;
        } else if (!strcmp(argv[i], "--members")) {
            options->members = true;
        } else if (!strcmp(argv[i], "--compact")) {
            options->compact = true;
        } else if (!strcmp(argv[i], "--reclaim")) {
            if (!option_value(argc, argv, &i, &value) ||
                strlen(value) != 64)
                return false;
            for (unsigned j = 0; j < 32; j++) {
                char hi = value[j * 2], lo = value[j * 2 + 1];
                int a = hi >= '0' && hi <= '9' ? hi - '0'
                        : hi >= 'a' && hi <= 'f' ? hi - 'a' + 10 : -1;
                int b = lo >= '0' && lo <= '9' ? lo - '0'
                        : lo >= 'a' && lo <= 'f' ? lo - 'a' + 10 : -1;
                if (a < 0 || b < 0)
                    return false;
                options->cut[j] = (uint8_t)(a << 4 | b);
            }
            options->reclaim = true;
        } else if (!strcmp(argv[i], "--conflicts")) {
            options->conflicts = true;
        } else if (!strcmp(argv[i], "--index-mem")) {
            if (!option_value(argc, argv, &i, &value) ||
                !parse_u64(value, &options->index_mem) || !options->index_mem)
                return false;
        } else if (!strcmp(argv[i], "--retire")) {
            if (!option_value(argc, argv, &i, &value) ||
                !parse_u32(value, &options->retire) || !options->retire)
                return false;
        } else if (!strcmp(argv[i], "--user")) {
            if (!option_value(argc, argv, &i, &options->user))
                return false;
        } else if (!strcmp(argv[i], "--sync-port")) {
            uint32_t port = 0;
            if (!option_value(argc, argv, &i, &value) ||
                !parse_u32(value, &port) || !port || port > 65535)
                return false;
            options->sync_port = (int)port;
        } else if (!strcmp(argv[i], "--nfs-port")) {
            uint32_t port = 0;
            if (!option_value(argc, argv, &i, &value) ||
                !parse_u32(value, &port) || !port || port > 65535)
                return false;
            options->nfs_port = (int)port;
        } else if (!strcmp(argv[i], "--sync-peer")) {
            if (options->peer_count == SF_SYNC_PEERS_MAX ||
                !option_value(argc, argv, &i, &value) ||
                !parse_peer(value, &options->peers[options->peer_count++]))
                return false;
        } else if (!strcmp(argv[i], "--sync-key")) {
            if (!option_value(argc, argv, &i, &options->key_path))
                return false;
        } else if (!strcmp(argv[i], "--sync-session")) {
            if (!option_value(argc, argv, &i, &value) ||
                !parse_u32(value, &options->session) || !options->session)
                return false;
        } else if (!strcmp(argv[i], "--sync-peer-session")) {
            if (options->peer_session_count == SF_SYNC_PEERS_MAX)
                return false;
            uint32_t *id = &options->peers[options->peer_session_count].session;
            if (!option_value(argc, argv, &i, &value) || !parse_u32(value, id) ||
                !*id)
                return false;
            options->peer_session_count++;
        } else {
            return false;
        }
    }
    return true;
}

// Each line is a long option without its dashes, then its value; parse_args
// takes them one by one, so file and command line accept the same.
static bool load_config(const char *path, Options *options)
{
    static char text[16384]; // options keep pointers into it
    static bool loaded;
    FILE *file = loaded ? NULL : fopen(path, "r");
    if (!file) {
        fprintf(stderr, "semfsd: %s: %s\n", path,
                loaded ? "only one -f" : strerror(errno));
        return false;
    }
    loaded = true;
    size_t len = fread(text, 1, sizeof text, file);
    bool ok = !ferror(file) && len < sizeof text && !memchr(text, 0, len);
    fclose(file);
    if (!ok) {
        fprintf(stderr, "semfsd: %s: not a text file below 16 KiB\n", path);
        return false;
    }
    text[len] = 0;
    unsigned number = 0;
    for (char *line = text, *next; line; line = next) {
        number++;
        next = strchr(line, '\n');
        if (next)
            *next++ = 0;
        line += strspn(line, " \t\r");
        size_t end = strlen(line);
        while (end && strchr(" \t\r", line[end - 1]))
            line[--end] = 0;
        if (!*line || *line == '#')
            continue;
        size_t name_len = strcspn(line, " \t");
        char *value = line + name_len + strspn(line + name_len, " \t");
        char name[32], program[] = "semfsd";
        snprintf(name, sizeof name, "--%.*s", (int)name_len, line);
        char *args[] = {program, name, value};
        if (!strcmp(name, "--help") || name_len > sizeof name - 3 ||
            !parse_args(*value ? 3 : 2, args, options)) {
            fprintf(stderr, "semfsd: %s:%u: unknown option, or a value it "
                            "does not take\n", path, number);
            return false;
        }
    }
    return true;
}

static bool parse_options(int argc, char **argv, Options *options)
{
    memset(options, 0, sizeof *options);
    if (!parse_args(argc, argv, options))
        return false;
    // These use what they need of a configuration file and ignore the rest.
    int modes = options->members + !!options->retire + options->compact +
                options->reclaim + options->conflicts + options->status;
    if (modes)
        return modes == 1 &&
               (options->status ? options->socket_path : options->wal_path);
    if (!options->wal_path || !options->socket_path)
        return false;
    if (!options->sync_port)
        return !options->session && !options->peer_count &&
               !options->peer_session_count && !options->key_path;
    // Peers pair with sessions in order; one socket, so one address family.
    if (!options->session || !options->peer_count || !options->key_path ||
        options->peer_count != options->peer_session_count)
        return false;
    for (unsigned i = 0; i < options->peer_count; i++) {
        const SfSyncPeer *peer = &options->peers[i];
        if (peer->session == options->session ||
            peer->addr.ss_family != options->peers[0].addr.ss_family)
            return false;
        for (unsigned j = 0; j < i; j++)
            if (options->peers[j].session == peer->session)
                return false;
    }
    return true;
}

static bool set_nonblocking(int fd)
{
    int flags = fcntl(fd, F_GETFL, 0);
    return flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

static void daemon_stop(Daemon *daemon);

// Loopback only: AUTH_SYS identities are not checked, so the listener must
// never be reachable from another host.
static bool nfs_bind(Daemon *daemon, int port)
{
    struct sockaddr_in address;
    memset(&address, 0, sizeof address);
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(UINT32_C(0x7f000001)); // 127.0.0.1
    address.sin_port = htons((uint16_t)port);
    int fd = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    if (fd < 0)
        return false;
    daemon->nfs_fd = fd;
    if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) < 0 ||
        bind(fd, (const struct sockaddr *)&address, sizeof address) < 0 ||
        !set_nonblocking(fd))
        return false;
    // Some clients ask the portmapper over UDP (OpenBSD, maybe Windows).
    fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0)
        return false;
    daemon->nfs_udp = fd;
    return bind(fd, (const struct sockaddr *)&address, sizeof address) == 0 &&
           set_nonblocking(fd);
}

static bool nfs_open(Daemon *daemon, int port, const char *wal_path)
{
    // Write verifier: new at every start, so clients resend unstable data.
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    uint64_t verf = ((uint64_t)now.tv_sec * 1000000000u + (uint64_t)now.tv_nsec) ^
                    ((uint64_t)getpid() << 40);
    return listen(daemon->nfs_fd, 4) == 0 &&
           sf_nfs_init(&daemon->nfs, &daemon->wal, &daemon->index, wal_path,
                       verf, (uint32_t)getuid(), (uint32_t)getgid(),
                       (uint16_t)port);
}

static bool daemon_init(Daemon *daemon, const Options *options)
{
    memset(daemon, 0, sizeof *daemon);
    for (unsigned i = 0; i < SF_DAEMON_CLIENTS; i++)
        daemon->clients[i].fd = -1;
    daemon->listen_fd = -1;
    daemon->wal.fd = -1;
    daemon->nfs_fd = daemon->nfs_udp = -1;
    for (unsigned i = 0; i < SF_NFS_CLIENTS; i++)
        daemon->nfs_clients[i].fd = -1;
    // A port below 1024 may need root, nothing after it does: files, sockets
    // and every byte from a client or peer belong to the --user.
    if (options->nfs_port && !nfs_bind(daemon, options->nfs_port)) {
        fprintf(stderr, "semfsd: NFS port %d: %s\n", options->nfs_port,
                strerror(errno));
        daemon_stop(daemon);
        return false;
    }
    if (!sf_priv_drop(options->user) ||
        !sf_wal_open(&daemon->wal, options->wal_path, true, true)) {
        daemon_stop(daemon);
        return false;
    }
    if (options->index_mem)
        sf_index_init_mem(&daemon->index, options->index_mem);
    if (!sf_index_load(&daemon->index, &daemon->wal)) {
        daemon_stop(daemon);
        return false;
    }
    if (options->sync_port) {
        SfSyncOptions sync = {options->session, (uint16_t)options->sync_port,
                              options->key_path, options->peers,
                              options->peer_count};
        if (!sf_sync_open(&daemon->sync, &sync, &daemon->wal,
                          &daemon->index)) {
            daemon_stop(daemon);
            return false;
        }
    }
    daemon->socket_path = options->socket_path;
    daemon->listen_fd = sf_p9_listen(options->socket_path);
    if (daemon->listen_fd < 0 || !set_nonblocking(daemon->listen_fd) ||
        (options->nfs_port &&
         !nfs_open(daemon, options->nfs_port, options->wal_path)) ||
        !sf_priv_confine(options->wal_path, options->socket_path)) {
        daemon_stop(daemon);
        return false;
    }
    return true;
}

static void close_client(DaemonClient *client)
{
    if (client->used && client->fd >= 0)
        close(client->fd);
    client->fd = -1;
    client->used = false;
    client->request_len = client->request_expected = 0;
    client->response_len = client->response_sent = 0;
}

static void nfs_close(NfsClient *client)
{
    if (client->used && client->fd >= 0)
        close(client->fd);
    memset(client, 0, offsetof(NfsClient, call));
    client->fd = -1;
}

static void daemon_stop(Daemon *daemon)
{
    for (unsigned i = 0; i < SF_DAEMON_CLIENTS; i++)
        close_client(&daemon->clients[i]);
    for (unsigned i = 0; i < SF_NFS_CLIENTS; i++)
        nfs_close(&daemon->nfs_clients[i]);
    if (daemon->nfs_fd >= 0)
        close(daemon->nfs_fd);
    if (daemon->nfs_udp >= 0)
        close(daemon->nfs_udp);
    daemon->nfs_fd = daemon->nfs_udp = -1;
    sf_sync_close(&daemon->sync);
    if (daemon->wal.fd >= 0 &&
        !sf_index_sessions_commit_all(&daemon->index, &daemon->wal))
        fprintf(stderr, "semfsd: session commit failed at shutdown\n");
    (void)sf_wal_sync(&daemon->wal);
    if (daemon->listen_fd >= 0) {
        close(daemon->listen_fd);
        unlink(daemon->socket_path);
    }
    daemon->listen_fd = -1;
    sf_wal_close(&daemon->wal);
}

static DaemonClient *free_client(Daemon *daemon)
{
    for (unsigned i = 0; i < SF_DAEMON_CLIENTS; i++)
        if (!daemon->clients[i].used)
            return &daemon->clients[i];
    return NULL;
}

static const char *node_state(const Daemon *daemon)
{
    const SfIndex *index = &daemon->index;
    if (daemon->wal.next_seq == UINT64_MAX)
        return "stopped writing, a flush of the log failed; restart it";
    if (sf_index_retired(index, index->self, NULL))
        return "read-only, retired; start it with a new log";
    if (daemon->sync.self_behind)
        return "read-only, its log is an old copy; start it with a new log";
    if (index->frozen)
        return "read-only until it has caught up with every peer";
    return "ready";
}

// Text of the status file: "ok" or "not ok", then a line for this node and
// one per peer.
static void write_status(void *ctx, char *text, size_t cap)
{
    const Daemon *daemon = ctx;
    char peers[SF_P9_STATUS_MAX - 128];
    const char *state = node_state(daemon);
    bool ok = sf_sync_status(&daemon->sync, peers, sizeof peers);
    ok = ok && !strcmp(state, "ready");
    snprintf(text, cap, "%s\nthis node: %s\n%s", ok ? "ok" : "not ok", state,
             peers);
}

static void accept_clients(Daemon *daemon)
{
    while (true) {
        DaemonClient *client = free_client(daemon);
        if (!client)
            return;
        int fd = accept(daemon->listen_fd, NULL, NULL);
        if (fd < 0) {
            if (errno == EINTR)
                continue;
            return;
        }
        if (!set_nonblocking(fd) ||
            !sf_p9_init(&client->session, &daemon->wal,
                        &daemon->index)) {
            close(fd);
            continue;
        }
        client->session.status = write_status;
        client->session.status_ctx = daemon;
        client->fd = fd;
        client->used = true;
        client->request_len = client->request_expected = 0;
        client->response_len = client->response_sent = 0;
    }
}

static size_t message_size(const uint8_t *p)
{
    return (size_t)p[0] | (size_t)p[1] << 8 |
           (size_t)p[2] << 16 | (size_t)p[3] << 24;
}

static bool client_process_frame(DaemonClient *client)
{
    if (client->request_len == 4) {
        size_t size = message_size(client->request);
        if (size < 7 || size > SF_P9_MAX_MSG ||
            size > client->session.msize)
            return false;
        client->request_expected = size;
    }
    if (client->request_expected &&
        client->request_len == client->request_expected) {
        if (!sf_p9_handle(&client->session, client->request,
                          client->request_expected, client->response,
                          sizeof client->response, &client->response_len))
            return false;
        client->response_sent = 0;
    }
    return true;
}

static bool client_read(DaemonClient *client)
{
    while (client->response_len == client->response_sent) {
        size_t want;
        if (client->request_len < 4) {
            want = 4 - client->request_len;
        } else {
            want = client->request_expected - client->request_len;
        }
        ssize_t got = recv(client->fd, client->request + client->request_len,
                           want, 0);
        if (got < 0 && errno == EINTR)
            continue;
        if (got < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return true;
        if (got <= 0)
            return false;
        client->request_len += (size_t)got;
        if (!client_process_frame(client))
            return false;
        if (client->request_len == client->request_expected &&
            client->request_expected) {
            client->request_len = 0;
            client->request_expected = 0;
            return true;
        }
    }
    return true;
}

static bool client_write(DaemonClient *client)
{
    while (client->response_sent < client->response_len) {
        ssize_t sent = send(client->fd, client->response + client->response_sent,
                            client->response_len - client->response_sent, 0);
        if (sent < 0 && errno == EINTR)
            continue;
        if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return true;
        if (sent <= 0)
            return false;
        client->response_sent += (size_t)sent;
    }
    client->response_len = 0;
    client->response_sent = 0;
    client->request_len = 0;
    client->request_expected = 0;
    return true;
}

static void nfs_accept(Daemon *daemon)
{
    for (unsigned i = 0; i < SF_NFS_CLIENTS; i++) {
        NfsClient *client = &daemon->nfs_clients[i];
        if (client->used)
            continue;
        int fd = accept(daemon->nfs_fd, NULL, NULL);
        if (fd < 0)
            return;
        if (!set_nonblocking(fd)) {
            close(fd);
            continue;
        }
        client->fd = fd;
        client->used = true;
    }
}

// One datagram, one reply; calls to anything but portmap are dropped.
static void nfs_udp(Daemon *daemon)
{
    static uint8_t datagram[1024], reply[1024];
    for (unsigned n = 0; n < 16; n++) {
        struct sockaddr_storage from;
        socklen_t from_len = sizeof from;
        ssize_t got = recvfrom(daemon->nfs_udp, datagram, sizeof datagram, 0,
                               (struct sockaddr *)&from, &from_len);
        if (got < 0)
            return;
        size_t len = 0;
        uint32_t prog = got >= 16 ? (uint32_t)datagram[12] << 24 |
                                        (uint32_t)datagram[13] << 16 |
                                        (uint32_t)datagram[14] << 8 |
                                        datagram[15]
                                  : 0;
        if (prog == SF_RPC_PROG_PORTMAP &&
            sf_nfs_handle(&daemon->nfs, datagram, (size_t)got, reply,
                          sizeof reply, &len))
            (void)sendto(daemon->nfs_udp, reply, len, 0,
                         (const struct sockaddr *)&from, from_len);
    }
}

// Reads until one whole call is in, answers it, and stops: the reply goes
// out before the next call is read.
static bool nfs_read(Daemon *daemon, NfsClient *client)
{
    while (!client->reply_len) {
        bool in_mark = client->mark_len < 4;
        uint8_t *dst = in_mark ? client->mark + client->mark_len
                               : client->call + client->call_len;
        size_t want = in_mark ? 4 - client->mark_len : client->frag_left;
        ssize_t got = recv(client->fd, dst, want, 0);
        if (got < 0 && errno == EINTR)
            continue;
        if (got < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return true;
        if (got <= 0)
            return false;
        if (in_mark) {
            client->mark_len += (size_t)got;
            if (client->mark_len < 4)
                continue;
            uint32_t mark = (uint32_t)client->mark[0] << 24 |
                            (uint32_t)client->mark[1] << 16 |
                            (uint32_t)client->mark[2] << 8 | client->mark[3];
            client->last = mark >> 31;
            client->frag_left = mark & UINT32_C(0x7fffffff);
            if (client->frag_left > sizeof client->call - client->call_len)
                return false;
        } else {
            client->call_len += (size_t)got;
            client->frag_left -= (uint32_t)got;
        }
        if (client->frag_left)
            continue;
        if (in_mark && !client->last)
            return false; // empty fragments could keep us here for ever
        client->mark_len = 0;
        if (!client->last)
            continue;
        size_t len = 0;
        if (!sf_nfs_handle(&daemon->nfs, client->call, client->call_len,
                           client->reply + 4, sizeof client->reply - 4, &len))
            return false;
        uint32_t mark = UINT32_C(0x80000000) | (uint32_t)len;
        for (unsigned i = 0; i < 4; i++)
            client->reply[i] = (uint8_t)(mark >> (24 - 8 * i));
        client->reply_len = 4 + len;
        client->reply_sent = 0;
        client->call_len = 0;
    }
    return true;
}

static bool nfs_write(NfsClient *client)
{
    while (client->reply_sent < client->reply_len) {
        ssize_t sent = send(client->fd, client->reply + client->reply_sent,
                            client->reply_len - client->reply_sent, 0);
        if (sent < 0 && errno == EINTR)
            continue;
        if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return true;
        if (sent <= 0)
            return false;
        client->reply_sent += (size_t)sent;
    }
    client->reply_len = client->reply_sent = 0;
    return true;
}

static void run_daemon(Daemon *daemon)
{
    while (!stop_flag) {
        if (daemon->wal.next_seq == UINT64_MAX && !daemon->wal_failed) {
            daemon->wal_failed = true;
            fprintf(stderr, "semfsd: WAL flush failed; writes and sync stop "
                            "until a restart\n");
        }
        if (sf_index_sessions_active(&daemon->index))
            (void)sf_index_sessions_tick(&daemon->index, &daemon->wal,
                                         sf_index_now_ms());
        sf_sync_service(&daemon->sync, sf_monotonic_ns() / 1000u);
        struct pollfd fds[SF_DAEMON_CLIENTS + SF_NFS_CLIENTS + 3 + SF_SYNC_FDS];
        int kinds[SF_DAEMON_CLIENTS + SF_NFS_CLIENTS + 3 + SF_SYNC_FDS];
        int clients[SF_DAEMON_CLIENTS + SF_NFS_CLIENTS + 3 + SF_SYNC_FDS];
        // Sync sockets only wake poll; sf_sync_service does their I/O.
        nfds_t count = sf_sync_poll(&daemon->sync, fds);
        for (nfds_t i = 0; i < count; i++)
            kinds[i] = 3;
        if (free_client(daemon)) {
            fds[count] = (struct pollfd){daemon->listen_fd, POLLIN, 0};
            kinds[count] = 0;
            clients[count] = -1;
            count++;
        }
        for (unsigned i = 0; i < SF_DAEMON_CLIENTS; i++) {
            DaemonClient *client = &daemon->clients[i];
            if (!client->used)
                continue;
            short events = client->response_sent < client->response_len
                               ? POLLOUT
                               : POLLIN;
            fds[count] = (struct pollfd){client->fd, events, 0};
            kinds[count] = 2;
            clients[count] = (int)i;
            count++;
        }
        bool nfs_room = false;
        for (unsigned i = 0; i < SF_NFS_CLIENTS; i++) {
            NfsClient *client = &daemon->nfs_clients[i];
            if (!client->used) {
                nfs_room = true;
                continue;
            }
            short events = client->reply_len ? POLLOUT : POLLIN;
            fds[count] = (struct pollfd){client->fd, events, 0};
            kinds[count] = 5;
            clients[count] = (int)i;
            count++;
        }
        if (daemon->nfs_udp >= 0) {
            fds[count] = (struct pollfd){daemon->nfs_udp, POLLIN, 0};
            kinds[count] = 6;
            clients[count] = -1;
            count++;
        }
        if (daemon->nfs_fd >= 0 && nfs_room) {
            fds[count] = (struct pollfd){daemon->nfs_fd, POLLIN, 0};
            kinds[count] = 4;
            clients[count] = -1;
            count++;
        }
        int ready = poll(fds, count, sf_sync_timeout(&daemon->sync));
        if (ready < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        for (nfds_t i = 0; i < count; i++) {
            if (!fds[i].revents)
                continue;
            if (kinds[i] == 3) {
                continue;
            } else if (kinds[i] == 6) {
                nfs_udp(daemon);
            } else if (kinds[i] == 4) {
                nfs_accept(daemon);
            } else if (kinds[i] == 5) {
                NfsClient *client = &daemon->nfs_clients[clients[i]];
                short revents = fds[i].revents;
                if (!client->used)
                    continue;
                if ((revents & (POLLERR | POLLNVAL)) ||
                    ((revents & POLLHUP) && !(revents & POLLIN)) ||
                    ((revents & POLLIN) && !nfs_read(daemon, client)) ||
                    (client->reply_len && !nfs_write(client)))
                    nfs_close(client);
            } else if (kinds[i] == 0) {
                if (fds[i].revents & POLLIN)
                    accept_clients(daemon);
            } else {
                DaemonClient *client = &daemon->clients[clients[i]];
                if (!client->used)
                    continue;
                short revents = fds[i].revents;
                if ((revents & (POLLERR | POLLNVAL)) ||
                    ((revents & POLLHUP) && !(revents & POLLIN))) {
                    close_client(client);
                } else if (revents & POLLIN) {
                    if (!client_read(client))
                        close_client(client);
                    else if (client->response_len &&
                             !client_write(client))
                        close_client(client);
                } else if (revents & POLLOUT) {
                    if (!client_write(client))
                        close_client(client);
                }
            }
        }
    }
}

typedef struct {
    uint32_t origin;
    uint64_t vv;
} CutEntry;

static int cut_entry_cmp(const void *a, const void *b)
{
    uint32_t x = ((const CutEntry *)a)->origin;
    uint32_t y = ((const CutEntry *)b)->origin;
    return x < y ? -1 : x > y;
}

static void cut_digest(const SfIndex *index, uint8_t out[32])
{
    CutEntry sorted[SF_INDEX_ORIGINS_MAX];
    for (uint32_t i = 0; i < index->origin_count; i++) {
        sorted[i].origin = index->origins[i];
        sorted[i].vv = index->vv[i];
    }
    qsort(sorted, index->origin_count, sizeof sorted[0], cut_entry_cmp);
    SfSha256 sha;
    sf_sha256_init(&sha);
    uint8_t buf[12];
    for (uint32_t i = 0; i < index->origin_count; i++) {
        for (unsigned b = 0; b < 4; b++)
            buf[b] = (uint8_t)(sorted[i].origin >> (24 - 8 * b));
        for (unsigned b = 0; b < 8; b++)
            buf[4 + b] = (uint8_t)(sorted[i].vv >> (56 - 8 * b));
        sf_sha256_update(&sha, buf, sizeof buf);
    }
    sf_sha256_final(&sha, out);
}

static void print_cut(const SfIndex *index)
{
    uint8_t digest[32];
    cut_digest(index, digest);
    fputs("cut ", stdout);
    for (unsigned i = 0; i < sizeof digest; i++)
        printf("%02x", digest[i]);
    putchar('\n');
}

static void print_conflict(void *ctx, const char *derived, const char *path,
                           bool hidden, uint32_t origin, uint64_t oseq,
                           uint64_t mtime)
{
    (void)ctx;
    printf("%s\tfrom %s\torigin=%" PRIu32 " oseq=%" PRIu64
           " mtime=%" PRIu64 "%s\n",
           derived, path, origin, oseq, mtime, hidden ? " hidden" : "");
}

// Sends one 9P request and reads its answer. Returns the answer's length, or
// 0 if it is not of the type that answers this request.
static size_t ask(int fd, const uint8_t *request, uint8_t *reply, size_t cap)
{
    size_t size = message_size(request), len = 0;
    struct pollfd wait = {fd, POLLOUT, 0};
    if (poll(&wait, 1, 5000) != 1 ||
        send(fd, request, size, 0) != (ssize_t)size)
        return 0;
    wait.events = POLLIN;
    while (len < 7 || len < message_size(reply)) {
        if (len == cap || poll(&wait, 1, 5000) != 1)
            return 0;
        ssize_t got = recv(fd, reply + len, cap - len, 0);
        if (got <= 0)
            return 0;
        len += (size_t)got;
    }
    return reply[4] == request[4] + 1 ? len : 0;
}

// Prints the status file of the running daemon. 0: it says ok.
static int print_status(const char *path)
{
    // Tversion, then fid 1: attach to "status", open, read at offset 0.
    static const uint8_t version[] = {
        19, 0, 0, 0, SF_P9_TVERSION, 0xff, 0xff, 0, 16, 0, 0,
        6, 0, '9', 'P', '2', '0', '0', '0'};
    static const uint8_t attach[] = {
        25, 0, 0, 0, SF_P9_TATTACH, 1, 0, 1, 0, 0, 0, 0xff, 0xff, 0xff, 0xff,
        0, 0, 6, 0, 's', 't', 'a', 't', 'u', 's'};
    static const uint8_t open_fid[] = {12, 0, 0, 0, SF_P9_TOPEN, 1, 0,
                                       1, 0, 0, 0, 0};
    static const uint8_t read_fid[] = {23, 0, 0, 0, SF_P9_TREAD, 1, 0,
                                       1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                                       0, 8, 0, 0};
    static uint8_t reply[4096];
    struct sockaddr_un address;
    if (strlen(path) >= sizeof address.sun_path) {
        fprintf(stderr, "semfsd: socket path too long: %s\n", path);
        return 1;
    }
    memset(&address, 0, sizeof address);
    address.sun_family = AF_UNIX;
    memcpy(address.sun_path, path, strlen(path));
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0 || !set_nonblocking(fd) ||
        (connect(fd, (const struct sockaddr *)&address, sizeof address) != 0 &&
         errno != EINPROGRESS)) {
        fprintf(stderr, "semfsd: no daemon at %s\n", path);
        if (fd >= 0)
            close(fd);
        return 1;
    }
    size_t len = 0;
    if (ask(fd, version, reply, sizeof reply) &&
        ask(fd, attach, reply, sizeof reply) &&
        ask(fd, open_fid, reply, sizeof reply))
        len = ask(fd, read_fid, reply, sizeof reply);
    close(fd);
    if (len < 11) {
        fprintf(stderr, "semfsd: no answer from the daemon at %s; are all its "
                        "connections in use?\n", path);
        return 1;
    }
    fwrite(reply + 11, 1, len - 11, stdout);
    return len >= 14 && !memcmp(reply + 11, "ok\n", 3) ? 0 : 1;
}

// Offline membership admin on a WAL the daemon is not holding (WAL lock).
static int admin(const Options *options)
{
    SfWal *wal = &daemon_state.wal;
    SfIndex *index = &daemon_state.index;
    if (options->user && !sf_priv_drop(options->user)) // or the daemon cannot open the new log
        return 1;
    if (!sf_wal_open(wal, options->wal_path, false, true)) {
        fprintf(stderr, "semfsd: cannot open %s (in use or corrupt)\n",
                options->wal_path);
        return 1;
    }
    if (options->index_mem)
        sf_index_init_mem(index, options->index_mem);
    if (!sf_index_load(index, wal)) {
        fprintf(stderr, "semfsd: cannot open %s (in use or corrupt)\n",
                options->wal_path);
        sf_wal_close(wal);
        return 1;
    }
    index->gc_candidate = 0; // peers may not have these deletes yet
    int status = 0;
    if (options->reclaim) {
        uint8_t digest[32];
        cut_digest(index, digest);
        struct stat st;
        off_t before = fstat(wal->fd, &st) == 0 ? st.st_size : -1;
        if (memcmp(digest, options->cut, sizeof digest) != 0) {
            fprintf(stderr, "semfsd: cut does not match %s\n",
                    options->wal_path);
            status = 1;
        } else if (sf_index_reclaim(index, wal, options->wal_path) &&
                   fstat(wal->fd, &st) == 0) {
            printf("reclaimed %s: %lld -> %lld bytes\n", options->wal_path,
                   (long long)before, (long long)st.st_size);
        } else {
            fprintf(stderr, "semfsd: cannot reclaim %s\n", options->wal_path);
            status = 1;
        }
    } else if (options->compact) {
        struct stat st;
        off_t before = fstat(wal->fd, &st) == 0 ? st.st_size : -1;
        if (sf_index_compact(index, wal, options->wal_path) &&
            fstat(wal->fd, &st) == 0) {
            printf("compacted %s: %lld -> %lld bytes\n", options->wal_path,
                   (long long)before, (long long)st.st_size);
        } else {
            fprintf(stderr, "semfsd: cannot compact %s\n", options->wal_path);
            status = 1;
        }
    } else if (options->conflicts) {
        (void)sf_index_conflicts(index, print_conflict, NULL);
    } else if (options->retire) {
        uint64_t last = 0;
        if (sf_index_retire(index, wal, options->retire, NULL) &&
            sf_index_retired(index, options->retire, &last)) {
            printf("retired %" PRIu32 " after oseq %" PRIu64
                   "; restart semfsd to replicate\n",
                   options->retire, last);
        } else {
            fprintf(stderr, "semfsd: cannot retire %" PRIu32
                            " (unknown origin, this node, or retired node)\n",
                    options->retire);
            status = 1;
        }
    } else {
        printf("%-10s %-12s %s\n", "origin", "writes", "state");
        for (uint32_t i = 0; i < index->origin_count; i++) {
            uint32_t origin = index->origins[i];
            uint64_t last = 0;
            bool gone = sf_index_retired(index, origin, &last);
            printf("%-10" PRIu32 " %-12" PRIu64 " %s", origin, index->vv[i],
                   origin == index->self ? "self" : gone ? "retired" : "active");
            if (gone)
                printf(" (cut at %" PRIu64 ")", last);
            putchar('\n');
        }
        print_cut(index);
    }
    return sf_wal_close(wal) ? status : 1;
}

int main(int argc, char **argv)
{
#ifdef _WIN32
    os_main_init(&argc, &argv);
#else
    // Started without stdin, stdout or stderr, the WAL could get their
    // number and take our messages as data. Read-only: writes still fail.
    int fd;
    while ((fd = open("/dev/null", O_RDONLY | O_CLOEXEC)) >= 0 && fd <= 2)
        ;
    if (fd > 2)
        close(fd);
#endif
    Options options;
    if (!parse_options(argc, argv, &options)) {
        fprintf(stderr, "semfsd: invalid arguments; use --help\n");
        return 2;
    }
    if (options.members || options.retire || options.compact ||
        options.reclaim || options.conflicts)
        return admin(&options);
#ifndef _WIN32
    signal(SIGPIPE, SIG_IGN);
#endif
    if (options.status)
        return print_status(options.socket_path);
    // Before the socket exists: a SIGTERM right after a client could connect
    // killed the process outright (no fsync, socket left behind).
    install_signals();
    if (!daemon_init(&daemon_state, &options)) {
        fprintf(stderr, "semfsd: init failed\n");
        return 1;
    }
    run_daemon(&daemon_state);
    daemon_stop(&daemon_state);
    return 0;
}
