#define _XOPEN_SOURCE 700 // S_IFREG/S_IFDIR are XSI; glibc hides them otherwise
#define _DARWIN_C_SOURCE  // macFUSE headers need non-POSIX Darwin types
#define FUSE_USE_VERSION 31
#include "p9_client.h"

#include <errno.h>
#include <fuse.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

// semfsd is the only writer of its WAL; this mount is one of its 9P clients.
static SfP9Client client;

static const char *fuse_path(const char *path)
{
    return path && path[0] == '/' ? path : "/";
}

#ifdef __APPLE__
typedef struct fuse_darwin_attr SemfsAttr;
typedef fuse_darwin_fill_dir_t SemfsFillDir;
#else
typedef struct stat SemfsAttr;
typedef fuse_fill_dir_t SemfsFillDir;
#endif

static void set_attr(SemfsAttr *st, bool is_dir, uint64_t size)
{
    memset(st, 0, sizeof *st);
    mode_t mode = (mode_t)(is_dir ? S_IFDIR | 0755 : S_IFREG | 0644);
    nlink_t links = is_dir ? 2 : 1;
#ifdef __APPLE__
    st->mode = mode;
    st->nlink = links;
    st->size = (off_t)size;
    st->uid = getuid();
    st->gid = getgid();
#else
    st->st_mode = mode;
    st->st_nlink = links;
    st->st_size = (off_t)size;
    st->st_uid = getuid();
    st->st_gid = getgid();
#endif
}

static int semfs_getattr(const char *path, SemfsAttr *st,
                         struct fuse_file_info *fi)
{
    (void)fi;
    if (!st)
        return -EINVAL;
    bool is_dir = false;
    uint64_t size = 0;
    int rc = sf_p9c_getattr(&client, fuse_path(path), &is_dir, &size);
    if (!rc)
        set_attr(st, is_dir, size);
    return rc;
}

typedef struct {
    void *buf;
    SemfsFillDir filler;
} FillArg;

static int fill_one(void *arg, const char *name, bool is_dir, uint64_t size)
{
    (void)is_dir;
    (void)size;
    FillArg *fill = arg;
    return fill->filler(fill->buf, name, NULL, 0, 0);
}

static int semfs_readdir(const char *path, void *buf, SemfsFillDir filler,
                         off_t offset, struct fuse_file_info *fi,
                         enum fuse_readdir_flags flags)
{
    (void)offset;
    (void)fi;
    (void)flags;
    // Offset 0 to filler: kernel gets the whole listing in one call, no resume.
    if (filler(buf, ".", NULL, 0, 0) || filler(buf, "..", NULL, 0, 0))
        return 0;
    FillArg fill = {buf, filler};
    return sf_p9c_readdir(&client, fuse_path(path), fill_one, &fill);
}

static int semfs_open(const char *path, struct fuse_file_info *fi)
{
    return sf_p9c_open(&client, fuse_path(path), fi->flags);
}

static int semfs_read(const char *path, char *buf, size_t size, off_t offset,
                      struct fuse_file_info *fi)
{
    (void)fi;
    if (offset < 0)
        return -EINVAL;
    if (size > INT_MAX)
        size = INT_MAX;
    size_t got = 0;
    int rc = sf_p9c_read(&client, fuse_path(path), (uint64_t)offset, buf,
                         size, &got);
    return rc ? rc : (int)got;
}

static int semfs_write(const char *path, const char *buf, size_t size,
                       off_t offset, struct fuse_file_info *fi)
{
    (void)fi;
    if (offset < 0)
        return -EINVAL;
    if ((uint64_t)offset > SF_WAL_VALUE_MAX ||
        size > SF_WAL_VALUE_MAX - (size_t)offset)
        return -EFBIG;
    int rc = sf_p9c_write(&client, fuse_path(path), (uint64_t)offset, buf,
                          size);
    return rc ? rc : (int)size;
}

static int semfs_truncate(const char *path, off_t size,
                          struct fuse_file_info *fi)
{
    (void)fi;
    if (size < 0)
        return -EINVAL;
    if ((uint64_t)size > SF_WAL_VALUE_MAX)
        return -EFBIG;
    return sf_p9c_truncate(&client, fuse_path(path), (uint64_t)size);
}

static int exists(const char *path)
{
    bool is_dir = false;
    uint64_t size = 0;
    return sf_p9c_getattr(&client, fuse_path(path), &is_dir, &size);
}

// No timestamps stored; accept so O_TRUNC/touch (size+mtime setattr) succeed.
static int semfs_utimens(const char *path, const struct timespec tv[2],
                         struct fuse_file_info *fi)
{
    (void)tv;
    (void)fi;
    return exists(path);
}

// No owner/mode stored; accept so cp -p and mv's copy fallback succeed.
static int semfs_chmod(const char *path, mode_t mode,
                       struct fuse_file_info *fi)
{
    (void)mode;
    (void)fi;
    return exists(path);
}

static int semfs_chown(const char *path, uid_t uid, gid_t gid,
                       struct fuse_file_info *fi)
{
    (void)uid;
    (void)gid;
    (void)fi;
    return exists(path);
}

#ifdef __APPLE__
// mv's copy fallback (after EXDEV) copies st_flags, which are always 0 here.
static int semfs_chflags(const char *path, struct fuse_file_info *fi,
                         unsigned int flags)
{
    (void)fi;
    return flags ? -ENOTSUP : exists(path);
}
#endif

static int semfs_create(const char *path, mode_t mode,
                        struct fuse_file_info *fi)
{
    (void)mode;
    (void)fi;
    return sf_p9c_create(&client, fuse_path(path), false);
}

static int semfs_mkdir(const char *path, mode_t mode)
{
    (void)mode;
    return sf_p9c_create(&client, fuse_path(path), true);
}

static int semfs_unlink(const char *path)
{
    return sf_p9c_unlink(&client, fuse_path(path));
}

static int semfs_rmdir(const char *path)
{
    return sf_p9c_rmdir(&client, fuse_path(path));
}

#ifdef __APPLE__
#define SEMFS_NOREPLACE 4u // RENAME_EXCL
#else
#define SEMFS_NOREPLACE 1u // RENAME_NOREPLACE
#endif

static int semfs_rename(const char *from, const char *to, unsigned int flags)
{
    if (flags & ~SEMFS_NOREPLACE)
        return -EINVAL;
    return sf_p9c_rename(&client, fuse_path(from), fuse_path(to),
                         flags != 0);
}

// No kernel caching: another node's change must show on the next call, and
// a write is acknowledged only after its Rwrite, as with v9fs cache=none.
static void *semfs_init(struct fuse_conn_info *conn, struct fuse_config *cfg)
{
    (void)conn;
    cfg->entry_timeout = 0;
    cfg->negative_timeout = 0;
    cfg->attr_timeout = 0;
    cfg->direct_io = 1;
    return NULL;
}

static const struct fuse_operations semfs_ops = {
    .init = semfs_init,
    .getattr = semfs_getattr,
    .readdir = semfs_readdir,
    .open = semfs_open,
    .read = semfs_read,
    .write = semfs_write,
    .truncate = semfs_truncate,
    .utimens = semfs_utimens,
    .create = semfs_create,
    .mkdir = semfs_mkdir,
    .unlink = semfs_unlink,
    .rmdir = semfs_rmdir,
    .rename = semfs_rename,
    .chmod = semfs_chmod,
    .chown = semfs_chown,
#ifdef __APPLE__
    .chflags = semfs_chflags,
#endif
};

static void usage(const char *program)
{
    fprintf(stderr, "usage: %s --socket PATH MOUNTPOINT [fuse options]\n",
            program);
}

int main(int argc, char **argv)
{
    const char *socket_path = NULL;
    char *fuse_argv[64];
    int fuse_argc = 0;
    if (argc > 0)
        fuse_argv[fuse_argc++] = argv[0];
    // One connection, one request in flight: force single-threaded FUSE loop.
    fuse_argv[fuse_argc++] = "-s";
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--help")) {
            usage(argv[0]);
            return 0;
        }
        if (!strcmp(argv[i], "--socket")) {
            if (i + 1 >= argc) {
                usage(argv[0]);
                return 2;
            }
            socket_path = argv[++i];
            continue;
        }
        if (fuse_argc >= (int)(sizeof fuse_argv / sizeof fuse_argv[0])) {
            usage(argv[0]);
            return 2;
        }
        fuse_argv[fuse_argc++] = argv[i];
    }
    if (!socket_path || fuse_argc < 3) {
        usage(argv[0]);
        return 2;
    }
    // Below macFUSE's default 60 s daemon timeout: a hung semfsd fails calls.
    sf_p9c_init(&client, socket_path, 30000);
    int rc = sf_p9c_connect(&client);
    if (rc) {
        fprintf(stderr, "semfs_fuse: cannot reach semfsd at %s: %s\n",
                socket_path, strerror(-rc));
        return 1;
    }
    int status = fuse_main(fuse_argc, fuse_argv, &semfs_ops, NULL);
    sf_p9c_close(&client);
    return status;
}
