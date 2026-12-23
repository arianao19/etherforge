// Nothing a peer can see is ahead of the disk. White-box: a power cut between
// a heartbeat and the next fsync cannot be timed from outside the daemon.
#undef NDEBUG

#define main semfsd_main
#include "semfsd.c"
#undef main

#include <assert.h>

static Daemon daemon_state;

static int udp_socket(struct sockaddr_in *address)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    memset(address, 0, sizeof *address);
    address->sin_family = AF_INET;
    address->sin_addr.s_addr = htonl(UINT32_C(0x7f000001));
    socklen_t len = sizeof *address;
    assert(fd >= 0 && bind(fd, (const struct sockaddr *)address, len) == 0 &&
           getsockname(fd, (struct sockaddr *)address, &len) == 0);
    return fd;
}

static bool arrived(int fd)
{
    struct pollfd p = {fd, POLLIN, 0};
    uint8_t packet[WB_MTU + SF_AUTH_OVERHEAD];
    return poll(&p, 1, 200) == 1 && recv(fd, packet, sizeof packet, 0) > 0;
}

// synced: the heartbeat of a link whose log TCP carries, else the first one.
static void test_heartbeat(const char *path, bool synced)
{
    Daemon *d = &daemon_state;
    memset(d, 0, sizeof *d);
    struct sockaddr_in peer, own;
    int peer_fd = udp_socket(&peer);
    d->sync_fd = udp_socket(&own);
    d->bulk_out.fd = d->bulk_in.fd = -1;
    assert(sf_wal_open(&d->wal, path, true, true) &&
           sf_index_load(&d->index, &d->wal) &&
           sf_index_ensure_self(&d->index, &d->wal) && sf_wal_sync(&d->wal));
    d->durable_seq = d->wal.next_seq - 1;
    d->link_count = 1;
    Link *link = &d->links[0];
    memcpy(&link->addr, &peer, sizeof peer);
    link->addr_len = sizeof peer;
    WbConfig config = {101, 2500, 150000, 4, false, true};
    assert(wb_init(&link->out_tx, &link->out_rx_unused, config));
    if (synced) {
        link->handshake = true;
        link->peer_format = SF_WAL_FORMAT;
        d->bulk_out.fd = peer_fd;
        d->bulk_out.link = link;
        d->bulk_out.ready = true;
    }
    assert(sf_index_commit(&d->index, &d->wal, SF_WAL_PUT,
                           (const uint8_t *)"p/x", 3, (const uint8_t *)"v", 1,
                           NULL));
    link->next_seq = 1;
    assert(d->wal.synced_end < d->wal.valid_end);
    tx_step(d, link, now_us());
    assert(arrived(peer_fd) && d->wal.synced_end == d->wal.valid_end);

    // A log whose flush failed has no tip to announce.
    d->wal.next_seq = UINT64_MAX;
    tx_step(d, link, now_us());
    assert(!arrived(peer_fd));
    close(peer_fd);
    close(d->sync_fd);
    sf_index_free(&d->index);
    assert(sf_wal_close(&d->wal) && unlink(path) == 0);
}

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
    char sock[64], epoch[64];
    snprintf(sock, sizeof sock, "%s.sock", path);
    snprintf(epoch, sizeof epoch, "%s.epoch", path);
    struct sockaddr_in address;
    int fd = udp_socket(&address);
    close(fd);
    Options options;
    memset(&options, 0, sizeof options);
    options.wal_path = path;
    options.socket_path = sock;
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
    assert(daemon_state.wal_failed && daemon_state.bulk_out.fd < 0);
#endif
    daemon_stop(&daemon_state);
    unlink(epoch);
    assert(unlink(path) == 0);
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
    test_heartbeat(path, false);
    test_heartbeat(path, true);
    test_start(path);
    test_retire(path);
    puts("durable tests passed");
    return 0;
}
