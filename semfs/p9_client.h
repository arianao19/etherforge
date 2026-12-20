#ifndef SEMFS_P9_CLIENT_H
#define SEMFS_P9_CLIENT_H

#include "p9.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Blocking 9P2000 client for one semfsd socket. A call sends its requests
// (walk, the operation, clunk) together and then reads the replies in order,
// so most calls take one round trip. Calls take absolute paths, walk from
// the root fid and clunk their fid before returning, so no fid outlives a
// call and a reconnect re-walks nothing. Calls return 0 or a negative errno,
// except writes which return the bytes staged. A broken or malformed
// exchange drops the connection and fails the call with -EIO; the next call
// reconnects once (when a socket path is set) or fails with -ENOTCONN. A
// failed call is never retried: it may have been applied.
typedef struct {
    int fd; // -1 when not connected
    const char *path; // socket to reconnect to; NULL: no reconnect
    int timeout_ms; // bound on one request and its reply
    uint32_t msize;
    uint16_t tag; // next request tag
    uint16_t sent[4]; // tags awaiting a reply, oldest first
    int inflight;
    uint8_t tx[SF_P9_MAX_MSG];
    uint8_t rx[SF_P9_MAX_MSG];
    uint32_t generation; // bumped per connection; part of held handles
    uint64_t held_mask; // fids 2..31 kept open by handles (bit = fid)
} SfP9Client;

// Called per directory entry; nonzero stops the listing.
typedef int (*SfP9Fill)(void *arg, const char *name, bool is_dir,
                        uint64_t size);

void sf_p9c_init(SfP9Client *c, const char *socket_path, int timeout_ms);
int sf_p9c_connect(SfP9Client *c); // connect, Tversion, Tattach
int sf_p9c_adopt(SfP9Client *c, int fd); // same on a connected socket
void sf_p9c_close(SfP9Client *c);

int sf_p9c_getattr(SfP9Client *c, const char *path, bool *is_dir,
                   uint64_t *size);
int sf_p9c_readdir(SfP9Client *c, const char *path, SfP9Fill fill,
                   void *arg);
// open(2) checks; O_TRUNC with write access empties the file (Topen OTRUNC).
int sf_p9c_open(SfP9Client *c, const char *path, int flags);
int sf_p9c_read(SfP9Client *c, const char *path, uint64_t offset, void *buf,
                size_t len, size_t *got);
// pwrite semantics; returns the bytes staged (len on success) or a negative
// errno. A failure after some fragments returns their staged count.
int sf_p9c_write(SfP9Client *c, const char *path, uint64_t offset,
                 const void *buf, size_t len);
int sf_p9c_truncate(SfP9Client *c, const char *path, uint64_t size);
int sf_p9c_create(SfP9Client *c, const char *path, bool dir);
int sf_p9c_unlink(SfP9Client *c, const char *path);
int sf_p9c_rmdir(SfP9Client *c, const char *path);
// Atomic, also over an existing name of the same type (an empty directory
// for directories) and across directories. A non-empty source directory is
// -EXDEV, so mv falls back to copy and delete.
int sf_p9c_rename(SfP9Client *c, const char *from, const char *to,
                  bool noreplace);
// One fid kept open per handle until clunk: open, read, write, truncate,
// sync (blank Twstat) and clunk. The sync is the durable point for writes.
// A handle also names the connection generation, so a reconnect invalidates
// handles from the old socket instead of letting them name a new fid.
int sf_p9c_open_handle(SfP9Client *c, const char *path, int flags,
                       uint32_t *handle);
int sf_p9c_read_handle(SfP9Client *c, uint32_t handle, uint64_t offset,
                       void *buf, size_t len, size_t *got);
// Same return convention as sf_p9c_write.
int sf_p9c_write_handle(SfP9Client *c, uint32_t handle, uint64_t offset,
                        const void *buf, size_t len);
int sf_p9c_truncate_handle(SfP9Client *c, uint32_t handle, uint64_t size);
int sf_p9c_sync_handle(SfP9Client *c, uint32_t handle);
int sf_p9c_clunk_handle(SfP9Client *c, uint32_t handle);

#endif
