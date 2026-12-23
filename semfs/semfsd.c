#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700 // glibc < 2.12 shows pread/mkstemp only with XSI
#include "auth.h"
#include "index.h"
#include "nfs.h"
#include "p9_server.h"
#include "p9.h"
#include "sync.h"
#include "transport.h"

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

// Peers of one daemon; override at build time (static memory ~600 KiB each).
#ifndef SF_SYNC_PEERS_MAX
#define SF_SYNC_PEERS_MAX 8
#endif
#ifndef SF_DAEMON_CLIENTS
#define SF_DAEMON_CLIENTS 4
#endif
#ifndef SF_NFS_CLIENTS
#define SF_NFS_CLIENTS 4
#endif

typedef struct {
    struct sockaddr_storage addr;
    socklen_t addr_len;
    uint32_t session;
} PeerOption;

typedef struct {
    const char *wal_path;
    const char *socket_path;
    int sync_port;
    uint32_t session;
    PeerOption peers[SF_SYNC_PEERS_MAX];
    unsigned peer_count, peer_session_count;
    bool wifi;
    const char *key_path;
    int nfs_port;      // 0: no NFS listener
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

// One replication link: the peer's log is replayed in order over it.
typedef struct {
    struct sockaddr_storage addr;
    socklen_t addr_len;
    uint32_t session;
    WbTx out_tx;
    WbRx out_rx_unused;
    WbTx in_tx_unused;
    WbRx in_rx;
    SfSyncRx rx;
    SfAuth auth;
    bool heard; // received gossip: the peer's node is in our membership
    bool caught_up; // merged the peer's whole log at least once
    uint8_t record[SF_WAL_RECORD_MAX];
    uint64_t next_seq, active_seq, next_send;
    size_t record_len;
    uint16_t frag_index, frag_count, start_frag;
    bool active;
    bool resend_pending, resend_frag_only;
    uint64_t resend_seq, last_resend;
    uint16_t resend_frag;
    uint64_t frag_try_seq;
    uint16_t frag_try_at;
    unsigned frag_tries;
    SfAuth bulk_auth;    // TCP catch-up keys: own channel, own counter
    bool bulk_in;        // the peer streams its log to us over TCP
    uint64_t bulk_retry; // no outgoing catch-up to this peer before then
    uint64_t rejected;   // last record logged as rejected
    uint64_t reread;     // last record refused once and read again from 1
    uint64_t peer_run;   // run id in the peer's heartbeats; 0: none seen yet
    uint32_t run_epoch;  // highest peer epoch whose restart reset `rx`
    bool handshake;      // first heartbeat seen
    uint32_t peer_format;
    bool format_logged;
    uint64_t format_logged_run;
    uint64_t hello_heartbeat; // next heartbeat while a bulk hello waits
    bool bad_record_logged;
} Link;

// TCP catch-up. wirebus plays one packet per 2.5 ms slot, ~400 KB/s, which
// keeps live latency low but makes a long backlog slow; a far-behind peer
// gets it over TCP instead (kernel congestion control, RFC 8085 3.1), in the
// same sealed sync frames. Live records stay on wirebus. One stream each way.
enum {
    BULK_PAYLOAD = 16384,
    BULK_FRAME = 2 + SF_AUTH_OVERHEAD + BULK_PAYLOAD,
    BULK_MIN = 1000, // records behind before a catch-up stream is worth it
    BULK_HELLO = 11, // 'S' 'B' 1 seq[8]
    BULK_HELLO_WIRE = 2 + SF_AUTH_OVERHEAD + BULK_HELLO
};

typedef struct {
    int fd;            // -1: idle
    Link *link;        // NULL until the hello authenticates
    bool ready;        // hello exchanged
    uint64_t seq;      // sender: next record to stream
    uint64_t since;    // last progress, for the timeouts
    size_t len, off;   // pending bytes are buf[off, len)
    size_t rec_len;    // sender: bulk_rec holds record seq when nonzero
    uint16_t frag;     // sender: next fragment of that record
    size_t hello_len;
    uint8_t hello[BULK_HELLO_WIRE];
    uint8_t buf[4 * BULK_FRAME];
} Bulk;

// Latest snapshot (n = origin's own oseq, L = its lamport then) per node,
// gossiped in heartbeats; drives tombstone GC (Wuu & Bernstein 1984).
typedef struct {
    uint32_t origin;
    uint64_t n, lamport;
} Member;

typedef struct {
    int listen_fd;
    const char *socket_path;
    SfWal wal;
    SfIndex index;
    bool sync_on;
    int sync_fd;
    Link links[SF_SYNC_PEERS_MAX];
    unsigned link_count;
    Member members[SF_INDEX_ORIGINS_MAX];
    unsigned member_count;
    bool wal_failed; // logged once
    uint64_t durable_seq; // WAL fsynced through here; peers see no more
    uint64_t next_durable; // earliest next flush while sessions are staging
    bool auth_on;
    uint32_t epoch;  // ours, bumped and persisted at every start
    int epoch_fd;    // <wal>.epoch, fixed 22-byte lines rewritten in place
    DaemonClient clients[SF_DAEMON_CLIENTS];
    int bulk_listen;
    Bulk bulk_out, bulk_in;
    uint64_t run;    // random per start, in heartbeats: peers see a restart
    bool self_behind; // peers hold writes of our origin that our WAL lacks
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

static uint64_t now_us(void)
{
    return wb_monotonic_ns() / 1000u;
}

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
static bool parse_peer(const char *text, PeerOption *peer)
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
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_flags = AI_NUMERICSERV;
    if (getaddrinfo(host, colon + 1, &hints, &found) || !found)
        return false;
    bool ok = (size_t)found->ai_addrlen <= sizeof peer->addr; // signed on Cygwin
    if (ok) {
        memcpy(&peer->addr, found->ai_addr, found->ai_addrlen);
        peer->addr_len = (socklen_t)found->ai_addrlen;
    }
    freeaddrinfo(found);
    return ok;
}

static bool same_peer(const struct sockaddr_storage *a,
                      const struct sockaddr_storage *b)
{
    if (a->ss_family != b->ss_family)
        return false;
    // Copies, not pointer casts: reading storage as sockaddr_in breaks aliasing.
    if (a->ss_family == AF_INET) {
        struct sockaddr_in x, y;
        memcpy(&x, a, sizeof x);
        memcpy(&y, b, sizeof y);
        return x.sin_port == y.sin_port &&
               x.sin_addr.s_addr == y.sin_addr.s_addr;
    }
    if (a->ss_family == AF_INET6) {
        struct sockaddr_in6 x, y;
        memcpy(&x, a, sizeof x);
        memcpy(&y, b, sizeof y);
        return x.sin6_port == y.sin6_port &&
               !memcmp(&x.sin6_addr, &y.sin6_addr, sizeof x.sin6_addr);
    }
    return false;
}

static bool option_value(int argc, char **argv, int *index,
                         const char **value)
{
    if (*index + 1 >= argc)
        return false;
    *value = argv[++(*index)];
    return true;
}

static bool parse_options(int argc, char **argv, Options *options)
{
    memset(options, 0, sizeof *options);
    for (int i = 1; i < argc; i++) {
        const char *value = NULL;
        if (!strcmp(argv[i], "--help")) {
            puts("usage: semfsd --wal PATH --socket PATH [--wifi] "
                 "[--sync-port PORT --sync-session ID "
                 "(--sync-peer HOST:PORT|[IPV6]:PORT --sync-peer-session ID)... "
                 "[--sync-key FILE]] [--nfs-port PORT]\n"
                 "       semfsd --wal PATH --members\n"
                 "       semfsd --wal PATH --retire ORIGIN   (daemon stopped)\n"
                 "       semfsd --wal PATH --compact         (daemon stopped)\n"
                 "       semfsd --wal PATH --reclaim CUT     (daemon stopped)\n"
                 "       semfsd --wal PATH --conflicts       (daemon stopped)\n"
                 "       [--index-mem BYTES]  index heap cap (default: 25% RAM, "
"min 64 MiB, max 1 GiB on 32-bit)");
            exit(0);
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
        } else if (!strcmp(argv[i], "--wifi")) {
            options->wifi = true;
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
    if (options->members || options->retire || options->compact ||
        options->reclaim || options->conflicts)
        return options->wal_path && !options->socket_path &&
               !options->nfs_port && !options->sync_port &&
               !options->peer_count &&
               options->members + !!options->retire + options->compact +
                       options->reclaim + options->conflicts == 1;
    if (!options->wal_path || !options->socket_path)
        return false;
    if (!options->sync_port)
        return !options->session && !options->peer_count &&
               !options->peer_session_count && !options->key_path;
    // Peers pair with sessions in order; one socket, so one address family.
    if (!options->session || !options->peer_count ||
        options->peer_count != options->peer_session_count)
        return false;
    for (unsigned i = 0; i < options->peer_count; i++) {
        const PeerOption *peer = &options->peers[i];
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

static bool send_udp(Daemon *daemon, Link *link, const WbPacket *packet)
{
    uint8_t sealed[WB_MTU + SF_AUTH_OVERHEAD];
    const uint8_t *bytes = packet->bytes;
    size_t len = packet->len;
    if (daemon->auth_on) {
        if (!sf_auth_seal(&link->auth, packet->bytes, packet->len, sealed,
                          sizeof sealed, &len))
            return false;
        bytes = sealed;
    }
    ssize_t sent;
    do {
        sent = sendto(daemon->sync_fd, bytes, len, 0,
                      (const struct sockaddr *)&link->addr, link->addr_len);
    } while (sent < 0 && errno == EINTR);
    return sent == (ssize_t)len;
}

// Raw key bytes; owner-only like ssh keys, so a readable key fails closed.
static bool load_key(const char *path, uint8_t *key, size_t capacity,
                     size_t *len)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return false;
    struct stat st;
    bool ok = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
              !(st.st_mode & 077);
    ssize_t got = ok ? read(fd, key, capacity) : -1;
    close(fd);
    if (!ok)
        fprintf(stderr, "semfsd: sync key must be a regular file, mode 0600\n");
    else if (got < SF_AUTH_KEY_MIN)
        fprintf(stderr, "semfsd: sync key needs >= %d bytes\n",
                SF_AUTH_KEY_MIN);
    if (got < SF_AUTH_KEY_MIN)
        return false;
    *len = (size_t)got;
    return true;
}

// 22-byte lines "%010u %010u\n": line 0 is our epoch (second field: the
// single-peer epoch of older files), then one "session epoch" per peer.
enum { EPOCH_LINE = 22 };

static bool save_epochs(Daemon *daemon)
{
    char text[EPOCH_LINE * (SF_SYNC_PEERS_MAX + 1) + 1];
    size_t len = 0;
    for (unsigned i = 0; i <= daemon->link_count; i++) {
        uint32_t a = i ? daemon->links[i - 1].session : daemon->epoch;
        uint32_t b = i ? daemon->links[i - 1].auth.peer_epoch : 0;
        int n = snprintf(text + len, sizeof text - len,
                         "%010" PRIu32 " %010" PRIu32 "\n", a, b);
        if (n != EPOCH_LINE)
            return false;
        len += EPOCH_LINE;
    }
    // Truncate: stale lines from a run with more peers must not be read back.
    return pwrite(daemon->epoch_fd, text, len, 0) == (ssize_t)len &&
           ftruncate(daemon->epoch_fd, (off_t)len) == 0 &&
           sf_wal_durable(daemon->epoch_fd);
}

// The epoch must never repeat under one key (it is half the nonce), so it is
// bumped and made durable before any packet is sent.
static bool open_auth(Daemon *daemon, const Options *options)
{
    uint8_t key[256];
    size_t key_len = 0;
    char path[4096];
    int path_len = snprintf(path, sizeof path, "%s.epoch", options->wal_path);
    if (path_len < 0 || (size_t)path_len >= sizeof path ||
        !load_key(options->key_path, key, sizeof key, &key_len))
        return false;
    daemon->epoch_fd = open(path, O_RDWR | O_CREAT, 0600);
    if (daemon->epoch_fd < 0)
        return false;
    char text[EPOCH_LINE * (SF_SYNC_PEERS_MAX + 1) + 1] = {0};
    // Cygwin 2.5 (XP) returns garbage from pread on an empty file, not 0.
    struct stat st;
    ssize_t got = fstat(daemon->epoch_fd, &st) != 0 ? -1
                  : st.st_size == 0 ? 0
                  : pread(daemon->epoch_fd, text, sizeof text - 1, 0);
    uint32_t own = 0, legacy = 0, peer_epoch[SF_SYNC_PEERS_MAX] = {0};
    bool ok = got >= 0 && got % EPOCH_LINE == 0 &&
              (!got || sscanf(text, "%" SCNu32 " %" SCNu32, &own, &legacy) == 2);
    for (ssize_t at = EPOCH_LINE; ok && at < got; at += EPOCH_LINE) {
        uint32_t session = 0, epoch = 0;
        ok = sscanf(text + at, "%" SCNu32 " %" SCNu32, &session, &epoch) == 2;
        for (unsigned i = 0; ok && i < options->peer_count; i++)
            if (options->peers[i].session == session && epoch > peer_epoch[i])
                peer_epoch[i] = epoch; // highest wins: epochs never go back
    }
    if (got == EPOCH_LINE && options->peer_count == 1)
        peer_epoch[0] = legacy; // file from the single-peer daemon
    ok = ok && own < UINT32_MAX;
    // Keys depend on the session ids only, so another WAL (a new .epoch
    // file) under the same session must not reuse an epoch: start at the
    // clock in seconds when it is ahead. Peers also see it as a restart.
    time_t seconds = time(NULL);
    daemon->epoch = own + 1;
    if (seconds > 0 && (uint64_t)seconds < UINT32_MAX &&
        (uint32_t)seconds > daemon->epoch)
        daemon->epoch = (uint32_t)seconds;
    for (unsigned i = 0; ok && i < options->peer_count; i++)
        ok = sf_auth_init(&daemon->links[i].auth, key, key_len,
                          options->session, options->peers[i].session,
                          daemon->epoch, peer_epoch[i]) &&
             sf_auth_init_channel(&daemon->links[i].bulk_auth, key, key_len,
                                  options->session, options->peers[i].session,
                                  daemon->epoch, peer_epoch[i], 'b');
    daemon->link_count = options->peer_count; // save_epochs walks the links
    for (unsigned i = 0; ok && i < options->peer_count; i++)
        daemon->links[i].session = options->peers[i].session;
    ok = ok && save_epochs(daemon) && (got || sf_wal_sync_dir(path));
    for (volatile uint8_t *byte = key; byte < key + sizeof key; byte++)
        *byte = 0; // volatile: a plain memset of a dead buffer may be dropped
    if (!ok) {
        fprintf(stderr, "semfsd: cannot use epoch file %s\n", path);
        close(daemon->epoch_fd);
        daemon->epoch_fd = -1;
        return false;
    }
    // Hold the start until the clock passes our epoch (at most 2 s), so a
    // later start under this session, with any WAL, gets a higher one.
    while (seconds > 0 && daemon->epoch <= (uint64_t)seconds + 1 &&
           (uint64_t)time(NULL) <= daemon->epoch) {
        struct timespec pause = {0, 50000000};
        nanosleep(&pause, NULL);
    }
    daemon->auth_on = true;
    return true;
}

// Only has to differ between two starts: urandom (BCryptGenRandom on
// Windows), else clock and pid.
static uint64_t new_run_id(void)
{
    uint64_t id = 0;
#ifdef _WIN32
    if (!os_random(&id, sizeof id))
        id = 0;
#else
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd >= 0) {
        if (read(fd, &id, sizeof id) != (ssize_t)sizeof id)
            id = 0;
        close(fd);
    }
#endif
    if (!id)
        id = (uint64_t)time(NULL) << 32 ^ (uint64_t)getpid() << 8 ^ now_us();
    return id ? id : 1;
}

static bool open_sync(Daemon *daemon, const Options *options)
{
    if (options->key_path && !open_auth(daemon, options))
        return false;
    if (!options->key_path)
        fprintf(stderr, "semfsd: warning: sync traffic is not authenticated "
                        "or encrypted (use --sync-key)\n");
    int family = options->peers[0].addr.ss_family;
    int fd = socket(family, SOCK_DGRAM, 0);
    if (fd < 0)
        return false;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_storage local;
    socklen_t local_len;
    memset(&local, 0, sizeof local);
    if (family == AF_INET6) {
        struct sockaddr_in6 v6;
        memset(&v6, 0, sizeof v6);
        v6.sin6_family = AF_INET6;
        v6.sin6_port = htons((uint16_t)options->sync_port);
        v6.sin6_addr = in6addr_any;
        memcpy(&local, &v6, sizeof v6);
        local_len = sizeof v6;
    } else {
        struct sockaddr_in v4;
        memset(&v4, 0, sizeof v4);
        v4.sin_family = AF_INET;
        v4.sin_port = htons((uint16_t)options->sync_port);
        v4.sin_addr.s_addr = htonl(INADDR_ANY);
        memcpy(&local, &v4, sizeof v4);
        local_len = sizeof v4;
    }
    if (bind(fd, (const struct sockaddr *)&local, local_len) < 0 ||
        !set_nonblocking(fd)) {
        fprintf(stderr, "semfsd: sync port %d: %s\n", options->sync_port,
                strerror(errno));
        close(fd);
        return false;
    }
    uint64_t now = now_us();
    for (unsigned i = 0; i < options->peer_count; i++) {
        Link *link = &daemon->links[i];
        const PeerOption *peer = &options->peers[i];
        WbConfig out = {options->session, 2500, 150000, 4, options->wifi, true};
        WbConfig in = {peer->session, 2500, 150000, 4, options->wifi, true};
        if (!wb_init(&link->out_tx, &link->out_rx_unused, out) ||
            !wb_init(&link->in_tx_unused, &link->in_rx, in)) {
            close(fd);
            return false;
        }
        link->addr = peer->addr;
        link->addr_len = peer->addr_len;
        link->session = peer->session;
        link->next_seq = 1;
        link->next_send = now;
        sf_sync_rx_init(&link->rx);
    }
    daemon->link_count = options->peer_count;
    daemon->sync_fd = fd;
    daemon->sync_on = true;
    daemon->run = new_run_id();
    // Catch-up only with keys: unauthenticated sync gets no new listener.
    int tcp = daemon->auth_on ? socket(family, SOCK_STREAM, 0) : -1;
    if (tcp >= 0 &&
        (setsockopt(tcp, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) != 0 ||
         bind(tcp, (const struct sockaddr *)&local, local_len) != 0 ||
         listen(tcp, 4) != 0 || !set_nonblocking(tcp))) {
        int error = errno;
        close(tcp);
        tcp = -1;
        errno = error;
    }
    if (daemon->auth_on && tcp < 0)
        fprintf(stderr, "semfsd: warning: no TCP catch-up on port %d (%s); "
                        "UDP sync only\n", options->sync_port, strerror(errno));
    daemon->bulk_listen = tcp;
    return true;
}

static void daemon_stop(Daemon *daemon);

// Loopback only: AUTH_SYS identities are not checked, so the listener must
// never be reachable from another host.
static bool nfs_open(Daemon *daemon, int port, const char *wal_path)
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
        listen(fd, 4) < 0 || !set_nonblocking(fd))
        return false;
    // Some clients ask the portmapper over UDP (OpenBSD, maybe Windows).
    fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0)
        return false;
    daemon->nfs_udp = fd;
    if (bind(fd, (const struct sockaddr *)&address, sizeof address) < 0 ||
        !set_nonblocking(fd))
        return false;
    // Write verifier: new at every start, so clients resend unstable data.
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    uint64_t verf = ((uint64_t)now.tv_sec * 1000000000u + (uint64_t)now.tv_nsec) ^
                    ((uint64_t)getpid() << 40);
    return sf_nfs_init(&daemon->nfs, &daemon->wal, &daemon->index, wal_path,
                       verf, (uint32_t)getuid(), (uint32_t)getgid(),
                       (uint16_t)port);
}

static bool daemon_init(Daemon *daemon, const Options *options)
{
    memset(daemon, 0, sizeof *daemon);
    for (unsigned i = 0; i < SF_DAEMON_CLIENTS; i++)
        daemon->clients[i].fd = -1;
    daemon->sync_fd = -1;
    daemon->listen_fd = -1;
    daemon->epoch_fd = -1;
    daemon->bulk_listen = daemon->bulk_out.fd = daemon->bulk_in.fd = -1;
    daemon->nfs_fd = daemon->nfs_udp = -1;
    for (unsigned i = 0; i < SF_NFS_CLIENTS; i++)
        daemon->nfs_clients[i].fd = -1;
    if (!sf_wal_open(&daemon->wal, options->wal_path, true, true))
        return false;
    if (options->index_mem)
        sf_index_init_mem(&daemon->index, options->index_mem);
    if (!sf_index_load(&daemon->index, &daemon->wal)) {
        sf_wal_close(&daemon->wal);
        return false;
    }
    if (options->sync_port) {
        // Announce our origin from the first heartbeat; a node that has not
        // written yet does so only after catching up, so its stamps are never
        // below a horizon its peers already collected at. A killed run may
        // have left records that are read back but not on disk: sync them
        // before they count as durable.
        daemon->index.gc_candidate = 0;
        if (!sf_index_ensure_self(&daemon->index, &daemon->wal) ||
            !sf_wal_sync(&daemon->wal) || !open_sync(daemon, options)) {
            daemon_stop(daemon);
            return false;
        }
        // A log of ours from before stamps starts with a v1 record; those
        // merged from a peer are kept as v2.
        uint8_t *first = daemon->links[0].record;
        size_t len = 0;
        daemon->index.frozen =
            !sf_index_vv(&daemon->index, daemon->index.self) &&
            !(sf_wal_read(&daemon->wal, 1, first,
                          sizeof daemon->links[0].record, &len) &&
              first[4] == 1);
        daemon->durable_seq = daemon->wal.next_seq - 1;
    }
    daemon->socket_path = options->socket_path;
    daemon->listen_fd = sf_p9_listen(options->socket_path);
    if (daemon->listen_fd < 0 || !set_nonblocking(daemon->listen_fd) ||
        (options->nfs_port &&
         !nfs_open(daemon, options->nfs_port, options->wal_path))) {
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
    if (daemon->sync_fd >= 0)
        close(daemon->sync_fd);
    daemon->sync_fd = -1;
    if (daemon->epoch_fd >= 0)
        close(daemon->epoch_fd);
    daemon->epoch_fd = -1;
    int fds[] = {daemon->bulk_listen, daemon->bulk_out.fd, daemon->bulk_in.fd};
    for (unsigned i = 0; i < sizeof fds / sizeof fds[0]; i++)
        if (fds[i] >= 0)
            close(fds[i]);
    daemon->bulk_listen = daemon->bulk_out.fd = daemon->bulk_in.fd = -1;
    // Session keys must not outlive the daemon in a core dump or swap; the
    // volatile stores cannot be dropped as dead like a plain memset.
    for (unsigned i = 0; i < SF_SYNC_PEERS_MAX; i++) {
        volatile uint8_t *bytes = (volatile uint8_t *)&daemon->links[i].auth;
        for (size_t j = 0; j < sizeof daemon->links[i].auth; j++)
            bytes[j] = 0;
        bytes = (volatile uint8_t *)&daemon->links[i].bulk_auth;
        for (size_t j = 0; j < sizeof daemon->links[i].bulk_auth; j++)
            bytes[j] = 0;
    }
    if (!sf_index_sessions_commit_all(&daemon->index, &daemon->wal))
        fprintf(stderr, "semfsd: session commit failed at shutdown\n");
    (void)sf_wal_sync(&daemon->wal);
    if (daemon->listen_fd >= 0) {
        // NetBSD 11.1 can panic in this close when a client connects during
        // the stop: let no more in, then take out those still queued.
        unlink(daemon->socket_path);
        int fd;
        while ((fd = accept(daemon->listen_fd, NULL, NULL)) >= 0)
            close(fd);
        close(daemon->listen_fd);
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

// Heartbeat: 'S' 'H' tip[8] count[1] then count x (origin[4] n[8] lamport[8]).
// Older peers send 2 or 10 bytes (no gossip); both are still accepted. The
// first origin-0 entry carries the sender's run id in n, the next one "FM"
// 0x0000 + format u32; older nodes skip origin-0 entries and read only the
// first, and a sender without the FM entry is format 2.
enum { SF_GOSSIP_HEAD = 11, SF_GOSSIP_ENTRY = 20 };
_Static_assert(SF_GOSSIP_HEAD + (SF_INDEX_ORIGINS_MAX + 3) * SF_GOSSIP_ENTRY <=
                   SF_SYNC_HEADER + SF_SYNC_CHUNK,
               "gossip must fit one heartbeat payload");

static void put_be(uint8_t *p, uint64_t value, unsigned bytes)
{
    for (unsigned i = 0; i < bytes; i++)
        p[i] = (uint8_t)(value >> (8 * (bytes - 1 - i)));
}

static uint64_t get_be(const uint8_t *p, unsigned bytes)
{
    uint64_t value = 0;
    for (unsigned i = 0; i < bytes; i++)
        value = value << 8 | p[i];
    return value;
}

static size_t encode_heartbeat(const Daemon *daemon, uint8_t *payload)
{
    payload[0] = 'S';
    payload[1] = 'H';
    put_be(payload + 2, daemon->wal.next_seq, 8);
    size_t len = SF_GOSSIP_HEAD;
    unsigned count = 0;
    const SfIndex *index = &daemon->index;
    // Our own snapshot is exact: every later write of ours is stamped above it.
    if (index->self) {
        put_be(payload + len, index->self, 4);
        put_be(payload + len + 4, sf_index_vv(index, index->self), 8);
        put_be(payload + len + 12, index->lamport, 8);
        len += SF_GOSSIP_ENTRY;
        count++;
    }
    for (unsigned i = 0; i < daemon->member_count; i++) {
        const Member *m = &daemon->members[i];
        put_be(payload + len, m->origin, 4);
        put_be(payload + len + 4, m->n, 8);
        put_be(payload + len + 12, m->lamport, 8);
        len += SF_GOSSIP_ENTRY;
        count++;
    }
    put_be(payload + len, 0, 4);
    put_be(payload + len + 4, daemon->run, 8);
    put_be(payload + len + 12, 0, 8);
    len += SF_GOSSIP_ENTRY;
    count++;
    put_be(payload + len, 0, 4);
    put_be(payload + len + 4,
           (uint64_t)'F' << 56 | (uint64_t)'M' << 48 | SF_WAL_FORMAT, 8);
    put_be(payload + len + 12, 0, 8);
    len += SF_GOSSIP_ENTRY;
    count++;
    payload[10] = (uint8_t)count;
    return len;
}

// Format from the FM entry; absent means an older node, format 2.
static uint32_t heartbeat_format(const uint8_t *p, size_t len)
{
    if (len < SF_GOSSIP_HEAD ||
        len != SF_GOSSIP_HEAD + (size_t)p[10] * SF_GOSSIP_ENTRY)
        return 2;
    for (size_t at = SF_GOSSIP_HEAD; at < len; at += SF_GOSSIP_ENTRY)
        if (!get_be(p + at, 4) && p[at + 4] == 'F' && p[at + 5] == 'M' &&
            !p[at + 6] && !p[at + 7]) {
            uint32_t format = (uint32_t)get_be(p + at + 8, 4);
            return format ? format : 2;
        }
    return 2;
}

// Our own format matches; before the first heartbeat only heartbeats flow.
static bool link_synced(const Link *link)
{
    return link->handshake && link->peer_format == SF_WAL_FORMAT;
}

// H = min over known nodes of a snapshot lamport whose writes we all hold:
// no write still in flight can be stamped <= H, so a tombstone <= H can no
// longer lose to anything (Wuu & Bernstein 1984 matrix-clock stability).
static void update_horizon(Daemon *daemon)
{
    SfIndex *index = &daemon->index;
    uint64_t horizon = index->lamport;
    for (unsigned i = 0; i < daemon->link_count; i++)
        if (!daemon->links[i].heard)
            horizon = 0;
    for (unsigned i = 0; i < daemon->member_count; i++) {
        const Member *m = &daemon->members[i];
        if (sf_index_retired(index, m->origin, NULL))
            continue; // checked below: it writes nothing past its cut
        uint64_t bound = sf_index_vv(index, m->origin) >= m->n ? m->lamport : 0;
        if (bound < horizon)
            horizon = bound;
    }
    for (uint32_t i = 0; i < index->origin_count; i++) {
        uint32_t origin = index->origins[i];
        uint64_t last = 0;
        if (sf_index_retired(index, origin, &last)) {
            if (index->vv[i] < last)
                horizon = 0; // its last writes are still on the way
            continue;
        }
        bool known = !origin || origin == index->self;
        for (unsigned j = 0; !known && j < daemon->member_count; j++)
            known = daemon->members[j].origin == origin;
        if (!known)
            horizon = 0; // a writer we never heard from may still be behind
    }
    index->gc_candidate = horizon;
}

// A peer holds write oseq of our own origin, which our WAL lacks: it was
// restored from an older copy. New writes would reuse those dots, and peers
// would drop them as duplicates, so refuse local writes from now on.
static void check_self(Daemon *daemon, uint32_t origin, uint64_t oseq)
{
    SfIndex *index = &daemon->index;
    uint64_t have = sf_index_vv(index, origin);
    if (daemon->self_behind || !origin || origin != index->self ||
        oseq <= have)
        return;
    daemon->self_behind = true;
    index->frozen = true;
    fprintf(stderr, "semfsd: a peer holds write %" PRIu64 " of this node, "
                    "whose WAL ends at %" PRIu64 " (restored from an older "
                    "copy?); local writes are refused\n",
            oseq, have);
}

static void merge_gossip(Daemon *daemon, Link *link, const uint8_t *p,
                         size_t len)
{
    if (len < SF_GOSSIP_HEAD ||
        len != SF_GOSSIP_HEAD + (size_t)p[10] * SF_GOSSIP_ENTRY)
        return;
    for (size_t at = SF_GOSSIP_HEAD; at < len; at += SF_GOSSIP_ENTRY) {
        uint32_t origin = (uint32_t)get_be(p + at, 4);
        uint64_t n = get_be(p + at + 4, 8), lamport = get_be(p + at + 12, 8);
        check_self(daemon, origin, n);
        if (!origin || origin == daemon->index.self)
            continue;
        Member *m = NULL;
        for (unsigned i = 0; !m && i < daemon->member_count; i++)
            if (daemon->members[i].origin == origin)
                m = &daemon->members[i];
        if (!m) {
            if (daemon->member_count == SF_INDEX_ORIGINS_MAX)
                continue; // horizon stays 0 for writers we cannot track
            m = &daemon->members[daemon->member_count++];
            *m = (Member){origin, n, lamport};
        } else if (n > m->n || (n == m->n && lamport > m->lamport)) {
            m->n = n; // snapshots only grow: keep the newest
            m->lamport = lamport;
        }
    }
    link->heard = true;
    update_horizon(daemon);
}

// Nothing reaches a peer before it is on disk: a crash must never take back
// a dot or a lamport value a peer has already seen.
static bool make_durable(Daemon *daemon)
{
    if (daemon->wal.next_seq == UINT64_MAX)
        return false; // a flush failed: no real tip
    uint64_t last = daemon->wal.next_seq - 1;
    if (last <= daemon->durable_seq)
        return true;
    if (daemon->wal.synced_end >= daemon->wal.valid_end) {
        daemon->durable_seq = last; // a local commit just flushed it
        return true;
    }
    bool staging = sf_index_sessions_active(&daemon->index);
    uint64_t now = now_us();
    if (staging && now < daemon->next_durable)
        return false; // records wait at most 50 ms while a session stages
    if (!sf_wal_sync(&daemon->wal))
        return false;
    daemon->durable_seq = last;
    if (staging)
        daemon->next_durable = now + 50000;
    return true;
}

// wirebus seq is a non-wrapping u32: at 400 packets/s it runs out after ~124
// days. Start a fresh stream then; the peer reopens after 1 s and resends.
static bool link_send(Link *link, uint64_t now, const uint8_t *payload,
                      size_t len, WbPacket *data, WbPacket *parity)
{
    if (wb_send(&link->out_tx, now, payload, len, data, parity))
        return true;
    if (link->out_tx.last == UINT32_MAX)
        wb_init(&link->out_tx, &link->out_rx_unused, link->out_tx.cfg);
    return false;
}

static bool bulk_sending(const Daemon *daemon, const Link *link)
{
    return daemon->bulk_out.ready && daemon->bulk_out.link == link;
}

static void tx_step(Daemon *daemon, Link *link, uint64_t now)
{
    link->next_send += 2500;
    uint8_t payload[SF_SYNC_HEADER + SF_SYNC_CHUNK];
    size_t payload_len = 0;
    bool synced = link_synced(link);
    bool awaiting_hello = daemon->bulk_out.fd >= 0 &&
                          daemon->bulk_out.link == link &&
                          !daemon->bulk_out.ready;
    if (!synced || (awaiting_hello && now >= link->hello_heartbeat)) {
        // Only heartbeats until formats match. While our TCP hello waits for
        // its answer the receiver also needs our heartbeat first, so send one
        // every 50 ms and keep records moving over wirebus in between. The
        // tip is zero then: a tip with records still in flight would make the
        // receiver request a resend and reset this sender's cursor.
        if (!make_durable(daemon))
            return;
        payload_len = encode_heartbeat(daemon, payload);
        if (synced)
            memset(payload + 2, 0, 8);
        WbPacket data, parity;
        if (!link_send(link, now, payload, payload_len, &data, &parity))
            return;
        if (!send_udp(daemon, link, &data) ||
            (parity.len && !send_udp(daemon, link, &parity)))
            return;
        if (synced)
            link->hello_heartbeat = now + 50000;
        return;
    }
    if (link->resend_pending && now >= link->last_resend + 20000) {
        bool frag = link->resend_frag_only;
        if (frag &&
            (link->frag_try_seq != link->resend_seq ||
             link->frag_try_at != link->resend_frag)) {
            link->frag_try_seq = link->resend_seq;
            link->frag_try_at = link->resend_frag;
            link->frag_tries = 1;
        } else if (frag && ++link->frag_tries > 4) {
            // A peer that predates SF ignores it; after a few tries fall back
            // to restarting the whole record.
            frag = false;
            link->frag_tries = 0;
        }
        bool encoded = frag
            ? sf_sync_encode_frag_resend(link->resend_seq, link->resend_frag,
                                          payload, sizeof payload, &payload_len)
            : sf_sync_encode_resend(link->resend_seq, payload, sizeof payload,
                                    &payload_len);
        if (encoded) {
            WbPacket data, parity;
            if (!link_send(link, now, payload, payload_len, &data, &parity))
                return;
            if (!send_udp(daemon, link, &data) ||
                (parity.len && !send_udp(daemon, link, &parity)))
                return;
            link->last_resend = now;
            link->resend_pending = false;
            return;
        }
    }
    // fsync only for a record about to leave: older ones are durable, and a
    // receiver merging a stream would otherwise flush every 2.5 ms slot.
    if (link->next_seq > daemon->durable_seq && !make_durable(daemon))
        return;
    // While TCP carries the log, wirebus keeps heartbeats (tip + gossip).
    if (!link->active && !bulk_sending(daemon, link)) {
        size_t len = 0;
        if (sf_wal_read(&daemon->wal, link->next_seq, link->record,
                        sizeof link->record, &len)) {
            link->active = true;
            link->active_seq = link->next_seq;
            link->record_len = len;
            link->frag_count =
                (uint16_t)((len + SF_SYNC_CHUNK - 1) / SF_SYNC_CHUNK);
            link->frag_index =
                link->start_frag < link->frag_count ? link->start_frag : 0;
            link->start_frag = 0;
        }
    }
    uint64_t last_seq = link->active_seq;
    if (link->active) {
        if (!sf_sync_pack_fragment(link->active_seq, link->record,
                                   link->record_len, link->frag_index, payload,
                                   sizeof payload, &payload_len)) {
            link->active = false;
            return;
        }
        // One record per 2.5 ms slot capped sync at 400 records/s: fill the
        // rest of the slot with the next whole records that fit.
        uint8_t next[SF_SYNC_CHUNK];
        size_t next_len = 0;
        while (link->frag_count == 1 && last_seq < daemon->durable_seq &&
               payload_len + SF_SYNC_HEADER + SF_WAL_HEADER <= sizeof payload &&
               sf_wal_read(&daemon->wal, last_seq + 1, next,
                           sizeof payload - payload_len - SF_SYNC_HEADER,
                           &next_len)) {
            size_t added = 0;
            if (!sf_sync_pack_fragment(last_seq + 1, next, next_len, 0,
                                       payload + payload_len,
                                       sizeof payload - payload_len, &added))
                break;
            payload_len += added;
            last_seq++;
        }
    } else {
        // Idle: our WAL tip (a peer that lost our last record asks again)
        // plus membership gossip, neither ahead of the disk.
        if (!make_durable(daemon))
            return;
        payload_len = encode_heartbeat(daemon, payload);
    }
    WbPacket data, parity;
    if (!link_send(link, now, payload, payload_len, &data, &parity))
        return;
    if (!send_udp(daemon, link, &data) ||
        (parity.len && !send_udp(daemon, link, &parity)))
        return;
    if (link->active) {
        link->frag_index++;
        if (link->frag_index == link->frag_count) {
            link->active = false;
            if (last_seq < UINT64_MAX)
                link->next_seq = last_seq + 1;
        }
    }
}

static void request_resend(Link *link)
{
    if (link->bulk_in)
        return; // the TCP stream is in order; asked once when it ends
    // Resume right after the peer's last record merged here.
    link->resend_seq = link->rx.agreed + 1;
    link->resend_frag_only = false;
    link->frag_tries = 0;
    link->resend_pending = true;
}

static void request_frag_resend(Link *link)
{
    if (link->bulk_in)
        return;
    if (!link->rx.active || link->rx.next_frag >= link->rx.frag_count) {
        request_resend(link);
        return;
    }
    link->resend_seq = link->rx.seq;
    link->resend_frag = link->rx.next_frag;
    link->resend_frag_only = true;
    link->resend_pending = true;
}

// The peer restarted: `agreed` counted its previous run's log, which the new
// one need not extend. Read it again from 1; merge dedups by dot.
static void peer_restarted(Link *link)
{
    sf_sync_rx_init(&link->rx);
    link->peer_run = 0;
    link->rejected = 0;
    link->reread = 0;
    link->handshake = false;
    link->format_logged = false;
    link->format_logged_run = 0;
    link->hello_heartbeat = 0;
    link->bad_record_logged = false;
    request_resend(link);
}

// A higher authentic epoch, first seen on UDP or TCP, is a new peer run.
static void peer_epoch(Link *link, uint32_t epoch)
{
    if (epoch <= link->run_epoch)
        return;
    link->run_epoch = epoch;
    peer_restarted(link);
}

// Run id from a heartbeat's origin-0 entry; 0 if the peer sends none.
static uint64_t heartbeat_run(const uint8_t *p, size_t len)
{
    if (len < SF_GOSSIP_HEAD ||
        len != SF_GOSSIP_HEAD + (size_t)p[10] * SF_GOSSIP_ENTRY)
        return 0;
    for (size_t at = SF_GOSSIP_HEAD; at < len; at += SF_GOSSIP_ENTRY)
        if (!get_be(p + at, 4))
            return get_be(p + at + 4, 8);
    return 0;
}

// One sync payload from the link's peer, over UDP or TCP.
static enum SfSyncResult merge_payload(Daemon *daemon, Link *link,
                                       const uint8_t *bytes, size_t len)
{
    uint64_t seq = 0;
    enum SfSyncResult applied = sf_sync_rx_apply(
        &link->rx, &daemon->wal, &daemon->index, bytes, len, &seq);
    if (applied == SF_SYNC_INVALID && link->rx.unparseable &&
        !link->bad_record_logged) {
        link->bad_record_logged = true;
        fprintf(stderr, "semfsd: peer session %" PRIu32
                        " sent an unparseable record (version %u); "
                        "not merged\n",
                link->session, (unsigned)link->rx.unparseable_version);
    }
    if (applied == SF_SYNC_FRAG_GAP)
        request_frag_resend(link);
    else if (applied == SF_SYNC_GAP)
        request_resend(link);
    else if (applied == SF_SYNC_INVALID && seq) {
        SfStamp stamp = {0};
        bool parsed = sf_wal_parse_record(link->rx.record, link->rx.total,
                                          NULL, NULL, NULL, NULL, NULL, NULL);
        if (parsed)
            sf_wal_record_stamp(link->rx.record, &stamp);
        // A gap in an origin's dots: a peer's log holds each origin in order,
        // so `agreed` counted another run of it. It restarted before we heard
        // its new run id, which it sends only when idle, and this refusal
        // keeps it busy. Read it once more from 1; dots dedup. Other refusals
        // (capacity, watermark, own origin) are retried from `agreed` as is.
        if (parsed && seq != link->reread &&
            stamp.oseq > sf_index_vv(&daemon->index, stamp.origin) + 1) {
            link->reread = seq;
            sf_sync_rx_init(&link->rx);
            request_resend(link);
        } else if (seq != link->rejected) {
            // The stalled link offers the same record again every 20 ms (and
            // every TCP retry); one line per record, not ~30 a second forever.
            link->rejected = seq;
            if (parsed)
                check_self(daemon, stamp.origin, stamp.oseq);
            fprintf(stderr, "semfsd: rejected record %" PRIu64
                            " from peer session %" PRIu32 "\n",
                    seq, link->session);
        }
    }
    // A packed payload may merge records and then stop at a gap.
    if (applied != SF_SYNC_INCOMPLETE)
        update_horizon(daemon);
    if (applied == SF_SYNC_OK) {
        static bool told;
        if (!told && sf_index_retired(&daemon->index, daemon->index.self,
                                      NULL)) {
            told = true; // local writes now fail; rejoin with a new WAL
            fprintf(stderr, "semfsd: this node was retired by a peer; "
                            "local writes are refused\n");
        }
    }
    return applied;
}

static void sync_rx_play(Daemon *daemon, Link *link, uint64_t now)
{
    WbData data;
    while (true) {
        enum WbResult result = wb_play(&link->in_rx, now, &data);
        if (result == WB_CLOSED) {
            // wirebus closes a stream for good after 1 s of peer silence
            // (pause, outage); reopen it and catch up from what we merged.
            if (wb_init(&link->in_tx_unused, &link->in_rx,
                        link->in_tx_unused.cfg))
                request_resend(link);
            break;
        }
        if (result == WB_WAIT)
            break;
        if (result == WB_GAP) {
            if (link->rx.active)
                request_frag_resend(link);
            else
                request_resend(link);
            continue;
        }
        if ((data.len == 2 || data.len >= 10) && data.bytes[0] == 'S' &&
            data.bytes[1] == 'H') {
            // Without a key this is the only restart signal; check it before
            // `agreed` is compared with the tip. Records merged before the
            // first run id may be from an earlier run: read them again.
            uint64_t run = heartbeat_run(data.bytes, data.len);
            if (run && run != link->peer_run &&
                (link->peer_run || (!daemon->auth_on && link->rx.agreed)))
                peer_restarted(link);
            if (run)
                link->peer_run = run;
            uint32_t format = heartbeat_format(data.bytes, data.len);
            if (!link->handshake) {
                link->handshake = true;
                link->peer_format = format;
            }
            if (link->peer_format != SF_WAL_FORMAT) {
                if (!link->format_logged ||
                    link->format_logged_run != link->peer_run) {
                    link->format_logged = true;
                    link->format_logged_run = link->peer_run;
                    fprintf(stderr, "semfsd: peer session %" PRIu32
                                    " uses WAL format %" PRIu32
                                    ", this node %u: not syncing; "
                                    "run the same format on both\n",
                            link->session, link->peer_format,
                            (unsigned)SF_WAL_FORMAT);
                }
                continue;
            }
            uint64_t tip = data.len >= 10 ? get_be(data.bytes + 2, 8) : 0;
            // A zero tip carries only run id and format (handshake while
            // records are in flight): no resend and not caught up yet.
            if (data.len < 10 || tip) {
                // Peer is idle with records we have not merged: something was
                // lost; tx_step rate-limits the request.
                if (tip > link->rx.agreed + 1) {
                    if (link->rx.active)
                        request_frag_resend(link);
                    else
                        request_resend(link);
                } else {
                    link->caught_up = true;
                }
            }
            merge_gossip(daemon, link, data.bytes, data.len);
            // A fresh node writes once caught up with every peer: its stamps
            // then exceed any tombstone horizon those peers relied on.
            bool all = daemon->index.frozen && !daemon->self_behind;
            for (unsigned i = 0; all && i < daemon->link_count; i++)
                all = daemon->links[i].caught_up;
            if (all) {
                daemon->index.frozen = false;
                // A write of its own marks it as caught up: after a restart
                // it writes again even while a peer is away.
                (void)sf_index_commit(&daemon->index, &daemon->wal,
                                      SF_WAL_NOOP, NULL, 0, NULL, 0, NULL);
            }
            continue;
        }
        uint64_t requested = 0;
        if (sf_sync_decode_resend(data.bytes, data.len, &requested)) {
            // The stream's end sets next_seq; the peer asks again after it.
            if (requested <= daemon->wal.next_seq &&
                !bulk_sending(daemon, link)) {
                link->next_seq = requested;
                link->active = false;
                link->start_frag = 0;
            }
            continue;
        }
        uint16_t requested_frag = 0;
        if (sf_sync_decode_frag_resend(data.bytes, data.len, &requested,
                                       &requested_frag)) {
            if (requested <= daemon->wal.next_seq &&
                !bulk_sending(daemon, link)) {
                link->next_seq = requested;
                link->active = false;
                link->start_frag = requested_frag;
            }
            continue;
        }
        if (link_synced(link) && !link->bulk_in) // else TCP delivers in order
            (void)merge_payload(daemon, link, data.bytes, data.len);
    }
}

static void bulk_close(Daemon *daemon, Bulk *bulk, uint64_t now)
{
    if (bulk->fd >= 0)
        close(bulk->fd);
    Link *link = bulk->link;
    if (link && bulk == &daemon->bulk_in && link->bulk_in) {
        link->bulk_in = false;
        request_resend(link); // wirebus resumes after the last merged record
    }
    if (link && bulk == &daemon->bulk_out) {
        if (bulk->ready) {
            link->next_seq = bulk->seq; // the peer's resend corrects a loss
            link->active = false;
        }
        link->bulk_retry = now + 2000000;
    }
    bulk->fd = -1;
    bulk->link = NULL;
    bulk->ready = false;
    bulk->len = bulk->off = bulk->rec_len = bulk->hello_len = 0;
    bulk->frag = 0;
}

static bool bulk_queue(Bulk *bulk, SfAuth *auth, const uint8_t *payload,
                       size_t len)
{
    size_t room = sizeof bulk->buf - bulk->len, sealed = 0;
    if (room < 2 + SF_AUTH_OVERHEAD + len ||
        !sf_auth_seal(auth, payload, len, bulk->buf + bulk->len + 2, room - 2,
                      &sealed))
        return false;
    put_be(bulk->buf + bulk->len, sealed, 2);
    bulk->len += 2 + sealed;
    return true;
}

// False when the stream failed; pending bytes stay queued on EAGAIN.
static bool bulk_flush(Bulk *bulk, uint64_t now)
{
    while (bulk->off < bulk->len) {
        ssize_t sent = send(bulk->fd, bulk->buf + bulk->off,
                            bulk->len - bulk->off, 0);
        if (sent < 0 && errno == EINTR)
            continue;
        if (sent < 0) // ENOTCONN: a nonblocking connect still in progress
            return errno == EAGAIN || errno == EWOULDBLOCK || errno == ENOTCONN;
        bulk->off += (size_t)sent;
        bulk->since = now;
    }
    bulk->off = bulk->len = 0;
    return true;
}

// 1: hello read and authentic under auth, 0: not yet, -1: failed.
static int bulk_read_hello(Bulk *bulk)
{
    while (bulk->hello_len < BULK_HELLO_WIRE) {
        ssize_t got = recv(bulk->fd, bulk->hello + bulk->hello_len,
                           BULK_HELLO_WIRE - bulk->hello_len, 0);
        if (got < 0 && errno == EINTR)
            continue;
        if (got < 0)
            return errno == EAGAIN || errno == EWOULDBLOCK ||
                           errno == ENOTCONN
                       ? 0
                       : -1;
        if (got == 0)
            return -1;
        bulk->hello_len += (size_t)got;
    }
    return 1;
}

static bool bulk_open_hello(Bulk *bulk, SfAuth *auth, uint64_t *seq,
                            bool *advanced)
{
    uint8_t plain[BULK_HELLO_WIRE];
    size_t len = 0;
    if (get_be(bulk->hello, 2) != BULK_HELLO_WIRE - 2 ||
        !sf_auth_open(auth, bulk->hello + 2, BULK_HELLO_WIRE - 2, plain,
                      sizeof plain, &len, advanced) ||
        len != BULK_HELLO || plain[0] != 'S' || plain[1] != 'B' ||
        plain[2] != 1)
        return false;
    *seq = get_be(plain + 3, 8);
    return true;
}

static bool bulk_queue_hello(Bulk *bulk, SfAuth *auth, uint64_t seq)
{
    uint8_t hello[BULK_HELLO] = {'S', 'B', 1};
    put_be(hello + 3, seq, 8);
    return bulk_queue(bulk, auth, hello, sizeof hello);
}

static uint8_t bulk_rec[SF_WAL_RECORD_MAX]; // one outgoing stream per daemon

// Next payload of durable records: one fragment of a large record, or whole
// one-fragment records back to back (the layout sf_sync_rx_apply takes).
static size_t bulk_payload(Daemon *daemon, Bulk *bulk, uint8_t *payload)
{
    size_t len = 0, added = 0;
    while (bulk->seq <= daemon->durable_seq) {
        if (!bulk->rec_len &&
            !sf_wal_read(&daemon->wal, bulk->seq, bulk_rec, sizeof bulk_rec,
                         &bulk->rec_len)) {
            bulk->rec_len = 0;
            break;
        }
        size_t frags = (bulk->rec_len + SF_SYNC_CHUNK - 1) / SF_SYNC_CHUNK;
        if (frags > 1 ? len != 0
                      : len + SF_SYNC_HEADER + bulk->rec_len > BULK_PAYLOAD)
            break;
        if (!sf_sync_pack_fragment(bulk->seq, bulk_rec, bulk->rec_len,
                                   bulk->frag, payload + len,
                                   BULK_PAYLOAD - len, &added)) {
            bulk->rec_len = 0;
            break;
        }
        len += added;
        if (++bulk->frag < frags)
            break; // the next fragment goes in the next payload
        bulk->frag = 0;
        bulk->rec_len = 0;
        bulk->seq++;
        if (frags > 1)
            break;
    }
    return len;
}

static void bulk_connect(Daemon *daemon, Link *link, uint64_t now)
{
    Bulk *bulk = &daemon->bulk_out;
    link->bulk_retry = now + 2000000;
    int fd = socket(link->addr.ss_family, SOCK_STREAM, 0);
    if (fd < 0)
        return;
    if (!set_nonblocking(fd) ||
        (connect(fd, (const struct sockaddr *)&link->addr, link->addr_len) <
             0 &&
         errno != EINPROGRESS)) {
        close(fd);
        return;
    }
    bulk->fd = fd;
    bulk->link = link;
    bulk->since = now;
    if (!bulk_queue_hello(bulk, &link->bulk_auth, 0))
        bulk_close(daemon, bulk, now);
}

static void bulk_send(Daemon *daemon, uint64_t now)
{
    static uint8_t payload[BULK_PAYLOAD];
    Bulk *bulk = &daemon->bulk_out;
    Link *link = bulk->link;
    if (!bulk_flush(bulk, now) || now - bulk->since > 5000000 ||
        !link_synced(link)) {
        bulk_close(daemon, bulk, now);
        return;
    }
    if (!bulk->ready) {
        uint64_t from = 0;
        bool advanced = false;
        int got = bulk_read_hello(bulk);
        if (got > 0 && !bulk_open_hello(bulk, &link->bulk_auth, &from,
                                        &advanced))
            got = -1;
        if (advanced)
            peer_epoch(link, link->bulk_auth.peer_epoch);
        if (got > 0 && (!from || from > daemon->wal.next_seq))
            got = -1;
        if (got < 0)
            bulk_close(daemon, bulk, now);
        if (got <= 0)
            return;
        bulk->ready = true; // tx_step now leaves this link's log to us
        bulk->seq = from;
        bulk->since = now;
        link->active = false;
    }
    if (bulk->seq > daemon->durable_seq && !make_durable(daemon))
        return;
    // ~256 KiB of sealing per pass keeps the 2.5 ms wirebus slots on time.
    for (unsigned pass = 0; pass < 4; pass++) {
        while (sizeof bulk->buf - bulk->len >= BULK_FRAME) {
            size_t len = bulk_payload(daemon, bulk, payload);
            if (!len)
                break;
            if (!bulk_queue(bulk, &link->bulk_auth, payload, len)) {
                bulk_close(daemon, bulk, now);
                return;
            }
        }
        if (!bulk->len) { // caught up: live records go back to wirebus
            bulk_close(daemon, bulk, now);
            return;
        }
        if (!bulk_flush(bulk, now)) {
            bulk_close(daemon, bulk, now);
            return;
        }
        if (bulk->len)
            return; // socket full
    }
}

static void bulk_receive(Daemon *daemon, uint64_t now)
{
    Bulk *bulk = &daemon->bulk_in;
    while (daemon->bulk_listen >= 0) {
        int fd = accept(daemon->bulk_listen, NULL, NULL);
        if (fd < 0)
            break;
        // One stream at a time; a refused sender retries later.
        if (bulk->fd >= 0 || !set_nonblocking(fd)) {
            close(fd);
            continue;
        }
        bulk->fd = fd;
        bulk->since = now;
    }
    if (bulk->fd < 0)
        return;
    if (!bulk->link) {
        int got = bulk_read_hello(bulk);
        uint64_t ignored = 0;
        bool advanced = false;
        Link *link = NULL;
        for (unsigned i = 0; got > 0 && !link && i < daemon->link_count; i++)
            if (bulk_open_hello(bulk, &daemon->links[i].bulk_auth, &ignored,
                                &advanced))
                link = &daemon->links[i];
        // Before the reply: a restarted sender is read again from 1.
        if (link && advanced)
            peer_epoch(link, link->bulk_auth.peer_epoch);
        if (got > 0 && !link)
            got = -1;
        if (got < 0 || (!got && now - bulk->since > 2000000))
            bulk_close(daemon, bulk, now);
        if (got <= 0)
            return;
        bulk->link = link;
        bulk->since = now;
    }
    Link *link = bulk->link;
    if (!link_synced(link)) {
        // A sender opens its stream as soon as it sees our heartbeat, before
        // we saw its own. Holding the hello reply keeps the stream from being
        // accepted and dropped (or counted by a test proxy) before both sides
        // know the formats match. A restarted peer resets the handshake; the
        // ready stream is dropped then so it reconnects.
        if (bulk->ready || now - bulk->since > 2000000)
            bulk_close(daemon, bulk, now);
        return;
    }
    if (!bulk->ready) {
        // Reply with where to start: no gap, nothing merged twice.
        if (!bulk_queue_hello(bulk, &link->bulk_auth, link->rx.agreed + 1) ||
            !bulk_flush(bulk, now) || bulk->len) {
            bulk_close(daemon, bulk, now);
            return;
        }
        bulk->ready = true;
        bulk->since = now;
        link->bulk_in = true;
        link->resend_pending = false;
    }
    for (unsigned pass = 0; pass < 4; pass++) { // ~256 KiB, as bulk_send
        ssize_t got = recv(bulk->fd, bulk->buf + bulk->len,
                           sizeof bulk->buf - bulk->len, 0);
        if (got < 0 && errno == EINTR)
            continue;
        if (got < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            break;
        if (got <= 0) { // the sender caught us up, or the stream broke
            bulk_close(daemon, bulk, now);
            return;
        }
        bulk->len += (size_t)got;
        bulk->since = now;
        size_t at = 0;
        while (bulk->len - at >= 2) {
            size_t frame = (size_t)get_be(bulk->buf + at, 2), plain = 0;
            bool advanced = false;
            if (frame < SF_AUTH_OVERHEAD || frame > BULK_FRAME - 2) {
                bulk_close(daemon, bulk, now);
                return;
            }
            if (bulk->len - at < 2 + frame)
                break;
            uint8_t *body = bulk->buf + at + 2;
            enum SfSyncResult applied = SF_SYNC_INVALID;
            if (sf_auth_open(&link->bulk_auth, body, frame, body, frame,
                             &plain, &advanced))
                applied = merge_payload(daemon, link, body, plain);
            if (applied != SF_SYNC_OK && applied != SF_SYNC_DUPLICATE &&
                applied != SF_SYNC_INCOMPLETE) {
                bulk_close(daemon, bulk, now); // wirebus takes over
                return;
            }
            at += 2 + frame;
        }
        memmove(bulk->buf, bulk->buf + at, bulk->len - at);
        bulk->len -= at;
    }
    if (now - bulk->since > 5000000)
        bulk_close(daemon, bulk, now);
}

static void sync_service(Daemon *daemon)
{
    if (!daemon->sync_on)
        return;
    uint64_t now = now_us();
    for (unsigned i = 0; i < daemon->link_count; i++) {
        Link *link = &daemon->links[i];
        // The receiver plays one slot per 2.5 ms. poll() may sleep a whole
        // 10-20 ms tick (OpenBSD, old Linux, Windows), so send every slot
        // that came due; after a longer stall, restart the pace instead.
        for (unsigned burst = 0; now >= link->next_send && burst < 64; burst++)
            tx_step(daemon, link, now);
        if (now >= link->next_send)
            link->next_send = now + 2500;
        // Not back to a peer mid-stream: that echo is its own log, which
        // would halve both sides' catch-up rate; it follows the stream.
        if (daemon->bulk_out.fd < 0 && daemon->auth_on && !link->bulk_in &&
            link_synced(link) && now >= link->bulk_retry &&
            !daemon->wal_failed &&
            daemon->wal.next_seq > link->next_seq + BULK_MIN)
            bulk_connect(daemon, link, now);
        WbPacket packet;
        while (wb_retry(&link->out_tx, now, &packet)) {
            if (!send_udp(daemon, link, &packet))
                break;
        }
        sync_rx_play(daemon, link, now);
        while (wb_sack(&link->in_rx, now, &packet)) {
            if (!send_udp(daemon, link, &packet))
                break;
        }
    }
    if (daemon->bulk_out.fd >= 0)
        bulk_send(daemon, now);
    bulk_receive(daemon, now);
}

static void handle_udp(Daemon *daemon)
{
    while (true) {
        uint8_t buffer[WB_MTU + SF_AUTH_OVERHEAD + 1];
        struct sockaddr_storage source;
        socklen_t source_len = sizeof source;
        ssize_t got = recvfrom(daemon->sync_fd, buffer, sizeof buffer, 0,
                               (struct sockaddr *)&source, &source_len);
        if (got < 0 && errno == EINTR)
            continue;
        if (got < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return;
        if (got < 0)
            return;
        Link *link = NULL;
        for (unsigned i = 0; !link && i < daemon->link_count; i++)
            if (same_peer(&source, &daemon->links[i].addr))
                link = &daemon->links[i];
        if (!link)
            continue;
        size_t len = (size_t)got;
        bool advanced = false;
        // Forged, corrupted or replayed packets are dropped like losses.
        if (daemon->auth_on &&
            !sf_auth_open(&link->auth, buffer, len, buffer, sizeof buffer,
                          &len, &advanced))
            continue;
        if (advanced) {
            if (!save_epochs(daemon))
                fprintf(stderr, "semfsd: cannot persist peer epoch\n");
            // The new run's wirebus stream starts over at 1: take it now,
            // not after the old one times out. Old heartbeats go with it.
            (void)wb_init(&link->in_tx_unused, &link->in_rx,
                          link->in_tx_unused.cfg);
            link->peer_run = 0;
            peer_epoch(link, link->auth.peer_epoch);
        }
        got = (ssize_t)len;
        if (got < 4)
            continue;
        uint64_t now = now_us();
        if (buffer[3] == WB_SACK)
            (void)wb_ack(&link->out_tx, now, buffer, (size_t)got);
        else
            (void)wb_receive(&link->in_rx, now, buffer, (size_t)got);
    }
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
        sync_service(daemon);
        struct pollfd fds[SF_DAEMON_CLIENTS + SF_NFS_CLIENTS + 7];
        int kinds[SF_DAEMON_CLIENTS + SF_NFS_CLIENTS + 7];
        int clients[SF_DAEMON_CLIENTS + SF_NFS_CLIENTS + 7];
        nfds_t count = 0;
        // Catch-up sockets only wake poll; sync_service does their I/O.
        const Bulk *out = &daemon->bulk_out;
        int wake[] = {daemon->bulk_listen, daemon->bulk_in.fd, out->fd};
        for (unsigned i = 0; i < 3; i++) {
            if (wake[i] < 0)
                continue;
            short events = i == 2 && out->off < out->len ? POLLOUT : POLLIN;
            fds[count] = (struct pollfd){wake[i], events, 0};
            kinds[count] = 3;
            clients[count] = -1;
            count++;
        }
        if (free_client(daemon)) {
            fds[count] = (struct pollfd){daemon->listen_fd, POLLIN, 0};
            kinds[count] = 0;
            clients[count] = -1;
            count++;
        }
        if (daemon->sync_on) {
            fds[count] = (struct pollfd){daemon->sync_fd, POLLIN, 0};
            kinds[count] = 1;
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
        int timeout = daemon->sync_on ? 1 : 50;
        int ready = poll(fds, count, timeout);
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
            } else if (kinds[i] == 1) {
                if (fds[i].revents & POLLIN)
                    handle_udp(daemon);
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

// Offline membership admin on a WAL the daemon is not holding (WAL lock).
static int admin(const Options *options)
{
    SfWal *wal = &daemon_state.wal;
    SfIndex *index = &daemon_state.index;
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
        fprintf(stderr, "invalid arguments; use --help\n");
        return 2;
    }
    if (options.members || options.retire || options.compact ||
        options.reclaim || options.conflicts)
        return admin(&options);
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
