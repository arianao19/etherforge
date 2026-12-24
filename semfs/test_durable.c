// What a start and an offline retire leave on disk. White-box: a power cut
// between two steps cannot be timed from outside the daemon.
#undef NDEBUG

#define main semfsd_main
#include "semfsd.c"
#undef main

#include <assert.h>
#ifndef _WIN32
#include <sys/wait.h>
#endif

static Daemon daemon_state;

#ifndef _WIN32
static void on_alarm(int sig)
{
    (void)sig;
    stop_flag = 1;
}
#endif

// Records of a killed run are read back from the page cache: flush them
// before they count as durable.
static void test_start(const char *path)
{
    static SfIndex index;
    SfWal wal;
    SfStamp merged = {0, 1, 1};
    assert(sf_wal_open(&wal, path, true, true) && sf_index_load(&index, &wal) &&
           sf_index_ensure_self(&index, &wal) &&
           // From a peer's old log: no write of this node's own.
           sf_wal_append_stamped(&wal, &merged, SF_WAL_PUT, "p/x", 3, "v",
                                 1, NULL) &&
           sf_wal_close(&wal));
    char sock[64], key[64];
    snprintf(sock, sizeof sock, "%s.sock", path);
    snprintf(key, sizeof key, "%s.key", path);
    int fd = open(key, O_WRONLY | O_CREAT | O_EXCL, 0600);
    assert(fd >= 0 &&
           write(fd, "0123456789abcdef0123456789abcdef", 32) == 32 &&
           close(fd) == 0);
    struct sockaddr_in address;
    memset(&address, 0, sizeof address);
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(UINT32_C(0x7f000001));
    socklen_t len = sizeof address;
    fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0 && bind(fd, (const struct sockaddr *)&address, len) == 0 &&
           getsockname(fd, (struct sockaddr *)&address, &len) == 0);
    close(fd);
    Options options;
    memset(&options, 0, sizeof options);
    options.wal_path = path;
    options.socket_path = sock;
    options.key_path = key;
    options.sync_port = ntohs(address.sin_port);
    options.session = 1;
    memcpy(&options.peers[0].addr, &address, sizeof address);
    options.peers[0].addr_len = sizeof address;
    options.peers[0].session = 2;
    options.peer_count = options.peer_session_count = 1;
    assert(daemon_init(&daemon_state, &options));
    assert(daemon_state.wal.sync_count >= 1 && daemon_state.index.frozen);
#ifndef _WIN32
    // Said in the log also when no peer is there to be told less.
    daemon_state.wal.next_seq = UINT64_MAX;
    signal(SIGALRM, on_alarm);
    alarm(1);
    run_daemon(&daemon_state);
    assert(daemon_state.wal_failed && daemon_state.sync.listen_fd < 0);
#endif
    daemon_stop(&daemon_state);
}

// Offline retire near the memory cap: this process does not know what the
// peers have seen, so it may refuse but never collects tombstones.
static void test_retire(const char *path)
{
    static SfIndex index;
    SfWal wal;
    SfStamp lost = {7, 1, 1};
    sf_index_init(&index);
    assert(sf_wal_open(&wal, path, true, true) &&
           sf_wal_append_stamped(&wal, &lost, SF_WAL_PUT, "p/l", 3, "v", 1,
                                 NULL) &&
           sf_index_load(&index, &wal));
    index.gc_candidate = 0;
    assert(sf_index_write(&index, &wal, "/x", 0, "v", 1, NULL) &&
           sf_index_remove(&index, &wal, "/x", NULL));
    while (sf_index_vv(&index, index.self) < 32) // retire needs a new block
        assert(sf_index_write(&index, &wal, "/l", 0, "v", 1, NULL));
    uint64_t tip = wal.next_seq, used = index.mem_used;
    unsigned retired = 0;
    Options options;
    memset(&options, 0, sizeof options);
    options.wal_path = path;
    options.retire = 7;
    for (uint64_t room = 0; room < 1024; room += 64) {
        assert(sf_wal_close(&wal));
        options.index_mem = used + room;
        retired += !admin(&options);
        assert(sf_wal_open(&wal, path, false, true) &&
               sf_index_load(&index, &wal) && !index.gc_horizon);
        assert(wal.next_seq == tip || sf_wal_truncate(&wal, tip));
    }
    assert(retired);
    sf_index_free(&index);
    assert(sf_wal_close(&wal) && unlink(path) == 0);
}

int main(int argc, char **argv)
{
#ifdef _WIN32
    os_main_init(&argc, &argv);
#else
    (void)argc, (void)argv;
#endif
    char path[] = "/tmp/semfs-durable-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0 && close(fd) == 0 && unlink(path) == 0);
#ifdef _WIN32
    test_start(path);
#else
    // In a child: on OpenBSD the daemon confines its process for good.
    int status;
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        test_start(path);
        exit(0);
    }
    assert(waitpid(pid, &status, 0) == pid && status == 0);
#endif
    char key[64];
    snprintf(key, sizeof key, "%s.key", path);
    assert(unlink(key) == 0 && unlink(path) == 0);
    test_retire(path);
    puts("durable tests passed");
    return 0;
}
