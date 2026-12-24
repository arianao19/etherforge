#ifndef SEMFS_SYNC_H
#define SEMFS_SYNC_H

#include "auth.h"
#include "index.h"
#include "wal.h"

#ifdef _WIN32
#include "os.h"
#else
#include <poll.h>
#include <sys/socket.h>
#endif

// Peers of one node; override at build time (static memory ~280 KiB each).
#ifndef SF_SYNC_PEERS_MAX
#define SF_SYNC_PEERS_MAX 8
#endif

// Replication over TCP. Each node dials every peer and streams its own log to
// it; the answers on that connection say what the peer already holds. So a
// pair of nodes has two connections, one per direction, and a node that can
// only dial out still gets nothing: both must be reachable.
//
// dialer                              listener
//   hello: version, ids, nonce  --->
//                               <---  nonce, then sealed frames:
//                                     'V' version vector
//   'K' (keys proven)           --->
//   'R' records, 'H' heartbeat  --->
//                               <---  'V' after each heartbeat
enum {
    SF_SYNC_HELLO = 48,      // "SFS" 3, sender, receiver, WAL format, nonce
    SF_SYNC_NONCE = 32,
    SF_SYNC_HEAD = 4,        // length of the sealed bytes, tag not counted
    SF_SYNC_OVERHEAD = SF_SYNC_HEAD + SF_AUTH_TAG,
    SF_SYNC_PAYLOAD = 1 + 4 + SF_WAL_RECORD_MAX, // type, length, one record
    SF_SYNC_FRAME = SF_SYNC_OVERHEAD + SF_SYNC_PAYLOAD,
    SF_SYNC_MEMBER = 20,     // origin, write count, lamport
    // 'V' and 'H' payloads: position, flag, count, entries.
    SF_SYNC_SMALL = 11 + (SF_INDEX_ORIGINS_MAX + 1) * SF_SYNC_MEMBER,
    SF_SYNC_PENDING = 8      // accepted connections that proved no key yet
};
_Static_assert(SF_INDEX_ORIGINS_MAX < 255, "counts are one byte");

typedef struct {
    struct sockaddr_storage addr;
    socklen_t addr_len;
    uint32_t session;
} SfSyncPeer;

typedef struct {
    uint32_t session;        // this node's id
    uint16_t port;           // TCP, all interfaces
    const char *key_path;
    const SfSyncPeer *peers; // one address family
    unsigned peer_count;
} SfSyncOptions;

typedef struct {
    uint32_t count, origin[SF_INDEX_ORIGINS_MAX];
    uint64_t oseq[SF_INDEX_ORIGINS_MAX];
} SfVector;

typedef struct {
    int fd; // -1: closed
    uint64_t since; // last sign of life
    SfAuth auth;
} SfStream;

typedef struct {
    struct sockaddr_storage addr;
    socklen_t addr_len;
    uint32_t session;

    // Our log to the peer, over the connection we dialed.
    SfStream out;
    enum { SF_DIAL, SF_WAIT_NONCE, SF_WAIT_VECTOR, SF_STREAMING } state;
    uint64_t retry;       // no dial before then
    uint64_t next_seq;    // next record of our WAL to offer
    SfVector has;         // what the peer holds, as far as we know
    uint64_t base_seq;    // records before it are all in base (0: unknown)
    SfVector base;
    uint64_t beat_at, beat_mark; // last heartbeat: when, and what it said
    bool told_tip;        // this connection carried our whole log once
    bool sent;            // this connection carried a record
    uint8_t hello[SF_SYNC_HELLO];
    uint8_t small[SF_SYNC_OVERHEAD + SF_SYNC_SMALL];
    size_t small_len;
    uint8_t tx[SF_SYNC_FRAME];
    size_t tx_off, tx_len;

    // The peer's log to us, over the connection it dialed.
    SfStream in;
    bool heard;           // its heartbeat arrived: it is in our membership
    bool caught_up;       // we hold its whole log as of some heartbeat
    uint8_t rx[SF_SYNC_FRAME];
    size_t rx_len;
    uint8_t reply[SF_SYNC_OVERHEAD + SF_SYNC_SMALL];
    size_t reply_off, reply_len;

    uint32_t bad_origin;  // last record logged as rejected
    uint64_t bad_oseq;
    bool told_bad, told_format, told_dial;
} SfLink;

typedef struct {
    SfStream stream;
    SfLink *link; // NULL until the hello names a peer
    uint8_t in[SF_SYNC_HELLO];
    size_t in_len;
} SfPending;

// Latest snapshot (n = origin's own write count, lamport then) per node,
// gossiped in heartbeats; drives tombstone GC (Wuu & Bernstein 1984).
typedef struct {
    uint32_t origin;
    uint64_t n, lamport;
} SfMember;

typedef struct {
    bool on;
    SfWal *wal;
    SfIndex *index;
    uint32_t session;
    uint8_t key[256];
    size_t key_len;
    int listen_fd;
    SfLink links[SF_SYNC_PEERS_MAX];
    unsigned link_count;
    SfPending pending[SF_SYNC_PENDING];
    SfMember members[SF_INDEX_ORIGINS_MAX];
    unsigned member_count;
    uint64_t member_changes;
    uint64_t durable_seq;  // WAL fsynced through here; peers see no more
    uint64_t next_durable; // earliest next flush while sessions are staging
    bool self_behind;      // a peer holds writes of ours that our WAL lacks
    bool busy;             // the last pass stopped with work left
    bool told_retired, told_read;
    uint64_t records_sent; // for tests: what the vectors did not save
} SfSync;

// Largest number of descriptors sf_sync_poll adds.
enum { SF_SYNC_FDS = 1 + SF_SYNC_PENDING + 2 * SF_SYNC_PEERS_MAX };

// Reads the key and listens. The index must be loaded from wal; an index with
// no write of its own starts frozen until it holds every peer's log.
bool sf_sync_open(SfSync *sync, const SfSyncOptions *options, SfWal *wal,
                  SfIndex *index);
// All network work that is possible now; never blocks on a socket.
void sf_sync_service(SfSync *sync, uint64_t now_us);
nfds_t sf_sync_poll(const SfSync *sync, struct pollfd *fds);
// How long poll may sleep, in milliseconds.
int sf_sync_timeout(const SfSync *sync);
void sf_sync_close(SfSync *sync);
// One line per peer into text. True if every peer is connected both ways and
// holds the same writes as we do, as of its last answer.
bool sf_sync_status(const SfSync *sync, char *text, size_t cap);

#endif
