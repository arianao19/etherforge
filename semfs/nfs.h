#ifndef SEMFS_NFS_H
#define SEMFS_NFS_H

#include "index.h"
#include "wal.h"

// ONC RPC (RFC 5531) server for NFSv3 (RFC 1813), MOUNT v3 and portmap v2
// over one SfIndex. Pure: one call in, one reply out, no OS calls besides
// the index operations themselves.
enum {
    SF_NFS_IO_MAX = 65536,           // rtmax/wtmax: one read or write
    SF_NFS_PATH_MAX = 1024,          // same limit as 9P paths
    SF_NFS_NAME_MAX = 255,
    SF_NFS_FH_MAX = 64,              // NFS3_FHSIZE
    SF_NFS_MAX_CALL = SF_NFS_IO_MAX + 2048,  // largest WRITE call accepted
    SF_NFS_MAX_REPLY = SF_NFS_IO_MAX + 1024, // largest READ/READDIR reply
    SF_NFS_EXCL_SLOTS = 16           // remembered EXCLUSIVE creates
};

enum {
    SF_RPC_PROG_PORTMAP = 100000,
    SF_RPC_PROG_NFS = 100003,
    SF_RPC_PROG_MOUNT = 100005
};

typedef struct {
    char path[SF_NFS_PATH_MAX];
    uint8_t verf[8];
    uint64_t generation; // of the file it made; a later one is not its replay
    bool used;
} SfNfsExcl;

typedef struct {
    SfWal *wal;
    SfIndex *index;
    const char *path;     // WAL path, for statvfs in FSSTAT
    uint64_t write_verf;  // new on every daemon start (see COMMIT)
    uint32_t uid, gid;    // reported owner of every file
    uint16_t port;        // TCP port portmap GETPORT answers with
    unsigned excl_next;
    SfNfsExcl excl[SF_NFS_EXCL_SLOTS];
} SfNfs;

bool sf_nfs_init(SfNfs *nfs, SfWal *wal, SfIndex *index, const char *path,
                 uint64_t write_verf, uint32_t uid, uint32_t gid,
                 uint16_t port);
// call: one complete RPC message (record marking already removed). On true,
// reply holds *reply_len bytes to send; false means drop the connection
// (not a call, or too short to name its xid).
bool sf_nfs_handle(SfNfs *nfs, const uint8_t *call, size_t call_len,
                   uint8_t *reply, size_t capacity, size_t *reply_len);

#endif
