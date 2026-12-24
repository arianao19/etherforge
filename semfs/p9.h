#ifndef SEMFS_P9_H
#define SEMFS_P9_H

#include "index.h"
#include "wal.h"

enum {
    SF_P9_MAX_MSG = 65536,
    SF_P9_MAX_FIDS = 32,
    SF_P9_OTRUNC = 0x10,
    SF_P9_PATH_MAX = 1024,
    SF_P9_NAME_MAX = 255, // what the kernels' clients accept
    SF_P9_NOTAG = 0xffff
};
#define SF_P9_NOFID UINT32_C(0xffffffff)

enum {
    SF_P9_TVERSION = 100,
    SF_P9_RVERSION = 101,
    SF_P9_TAUTH = 102,
    SF_P9_RAUTH = 103,
    SF_P9_TATTACH = 104,
    SF_P9_RATTACH = 105,
    SF_P9_TERROR = 106,
    SF_P9_RERROR = 107,
    SF_P9_TFLUSH = 108,
    SF_P9_RFLUSH = 109,
    SF_P9_TWALK = 110,
    SF_P9_RWALK = 111,
    SF_P9_TOPEN = 112,
    SF_P9_ROPEN = 113,
    SF_P9_TCREATE = 114,
    SF_P9_RCREATE = 115,
    SF_P9_TREAD = 116,
    SF_P9_RREAD = 117,
    SF_P9_TWRITE = 118,
    SF_P9_RWRITE = 119,
    SF_P9_TCLUNK = 120,
    SF_P9_RCLUNK = 121,
    SF_P9_TREMOVE = 122,
    SF_P9_RREMOVE = 123,
    SF_P9_TSTAT = 124,
    SF_P9_RSTAT = 125,
    SF_P9_TWSTAT = 126,
    SF_P9_RWSTAT = 127
};

enum { SF_P9_STATUS_MAX = 2048 };

typedef struct {
    uint8_t type;
    uint32_t version;
    uint64_t path;
} SfP9Qid;

typedef struct {
    bool used, open, is_dir, dirty;
    bool status; // the status file; path is empty, so all but read refuse it
    uint32_t fid;
    uint8_t mode;
    uint64_t generation;
    char path[SF_P9_PATH_MAX];
    size_t path_len;
    uint64_t dir_offset; // where the next directory read continues,
    char dir_last[SF_P9_PATH_MAX]; // after this name
} SfP9Fid;

typedef struct {
    SfWal *wal;
    SfIndex *index;
    uint32_t msize;
    SfP9Fid fids[SF_P9_MAX_FIDS];
    // Attach with aname "status" names one read-only file outside the user's
    // tree, never stored or replicated. Topen takes the text; NULL: no file.
    void (*status)(void *ctx, char *text, size_t cap);
    void *status_ctx;
    char status_text[SF_P9_STATUS_MAX];
} SfP9Session;

bool sf_p9_init(SfP9Session *session, SfWal *wal, SfIndex *index);
bool sf_p9_handle(SfP9Session *session, const uint8_t *request,
                  size_t request_len, uint8_t *response, size_t capacity,
                  size_t *response_len);

#endif
