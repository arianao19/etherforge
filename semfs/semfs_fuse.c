#define _XOPEN_SOURCE 700 // S_IFREG/S_IFDIR are XSI; glibc hides them otherwise
#define _DARWIN_C_SOURCE  // macFUSE headers need non-POSIX Darwin types
#define FUSE_USE_VERSION 31
#include "fallback.h"

#include <errno.h>
#include <fuse.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static SfWal fuse_wal;
static SfIndex fuse_index;
static SfMount semfs_mount_state;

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
    if (!sf_mount_info(&semfs_mount_state, fuse_path(path), &is_dir, &size))
        return -ENOENT;
    set_attr(st, is_dir, size);
    return 0;
}

static int semfs_readdir(const char *path, void *buf, SemfsFillDir filler,
                         off_t offset, struct fuse_file_info *fi,
                         enum fuse_readdir_flags flags)
{
    (void)offset;
    (void)fi;
    (void)flags;
    // Offset 0 to filler: kernel gets the whole listing in one call, no resume.
    const char *dir = fuse_path(path);
    bool is_dir = false;
    uint64_t size = 0;
    if (!sf_mount_info(&semfs_mount_state, dir, &is_dir, &size))
        return -ENOENT;
    if (!is_dir)
        return -ENOTDIR;
    if (filler(buf, ".", NULL, 0, 0) || filler(buf, "..", NULL, 0, 0))
        return 0;
    static SfIndexEntry entries[SF_INDEX_MAX_ENTRIES]; // single-threaded (-s)
    size_t count = 0;
    if (!sf_mount_list(&semfs_mount_state, dir, entries,
                       SF_INDEX_MAX_ENTRIES, &count))
        return -EIO;
    char name[SF_WAL_KEY_MAX + 1];
    for (size_t i = 0; i < count; i++) {
        if (entries[i].name_len >= sizeof name)
            return -ENAMETOOLONG;
        memcpy(name, entries[i].name, entries[i].name_len);
        name[entries[i].name_len] = 0;
        if (filler(buf, name, NULL, 0, 0))
            break;
    }
    return 0;
}

static int semfs_open(const char *path, struct fuse_file_info *fi)
{
    bool is_dir = false;
    uint64_t size = 0;
    if (!sf_mount_info(&semfs_mount_state, fuse_path(path), &is_dir, &size))
        return -ENOENT;
    int access = fi->flags & O_ACCMODE;
    if (is_dir && access != O_RDONLY)
        return -EISDIR;
    // Linux libfuse3 enables atomic O_TRUNC: the kernel sends no setattr.
    if ((fi->flags & O_TRUNC) && access != O_RDONLY && size &&
        !sf_mount_truncate(&semfs_mount_state, fuse_path(path), 0))
        return -EIO;
    return 0;
}

static int semfs_read(const char *path, char *buf, size_t size, off_t offset,
                      struct fuse_file_info *fi)
{
    (void)fi;
    if (offset < 0)
        return -EINVAL;
    bool is_dir = false;
    uint64_t file_size = 0;
    if (!sf_mount_info(&semfs_mount_state, fuse_path(path), &is_dir,
                       &file_size))
        return -ENOENT;
    if (is_dir)
        return -EISDIR;
    if (size > INT_MAX)
        size = INT_MAX;
    size_t got = 0;
    if (!sf_mount_read(&semfs_mount_state, fuse_path(path),
                       (uint64_t)offset, buf, size, &got))
        return -EIO;
    return (int)got;
}

static int semfs_write(const char *path, const char *buf, size_t size,
                       off_t offset, struct fuse_file_info *fi)
{
    (void)fi;
    bool is_dir = false;
    uint64_t file_size = 0;
    if (!sf_mount_info(&semfs_mount_state, fuse_path(path), &is_dir,
                       &file_size))
        return -ENOENT;
    if (is_dir)
        return -EISDIR;
    if (offset < 0)
        return -EINVAL;
    if ((uint64_t)offset > SF_WAL_VALUE_MAX ||
        size > SF_WAL_VALUE_MAX - (size_t)offset)
        return -EFBIG;
    if (!sf_mount_write(&semfs_mount_state, fuse_path(path), (uint64_t)offset,
                        buf, size, NULL))
        return -EIO;
    return (int)size;
}

static int semfs_truncate(const char *path, off_t size,
                          struct fuse_file_info *fi)
{
    (void)fi;
    bool is_dir = false;
    uint64_t file_size = 0;
    if (!sf_mount_info(&semfs_mount_state, fuse_path(path), &is_dir,
                       &file_size))
        return -ENOENT;
    if (is_dir)
        return -EISDIR;
    if (size < 0)
        return -EINVAL;
    if ((uint64_t)size > SF_WAL_VALUE_MAX)
        return -EFBIG;
    return sf_mount_truncate(&semfs_mount_state, fuse_path(path),
                             (uint64_t)size)
               ? 0
               : -EIO;
}

// No timestamps stored; accept so O_TRUNC/touch (size+mtime setattr) succeed.
static int semfs_utimens(const char *path, const struct timespec tv[2],
                         struct fuse_file_info *fi)
{
    (void)tv;
    (void)fi;
    bool is_dir = false;
    uint64_t size = 0;
    return sf_mount_info(&semfs_mount_state, fuse_path(path), &is_dir, &size)
               ? 0
               : -ENOENT;
}

static bool exists(const char *path, bool *is_dir)
{
    uint64_t size = 0;
    return sf_mount_info(&semfs_mount_state, fuse_path(path), is_dir, &size);
}

// No owner/mode stored; accept so cp -p and mv's copy fallback succeed.
static int semfs_chmod(const char *path, mode_t mode,
                       struct fuse_file_info *fi)
{
    (void)mode;
    (void)fi;
    bool is_dir = false;
    return exists(path, &is_dir) ? 0 : -ENOENT;
}

static int semfs_chown(const char *path, uid_t uid, gid_t gid,
                       struct fuse_file_info *fi)
{
    (void)uid;
    (void)gid;
    return semfs_chmod(path, 0, fi);
}

static int make_node(const char *path, bool dir)
{
    bool is_dir = false;
    if (exists(path, &is_dir))
        return -EEXIST;
    return sf_index_create(semfs_mount_state.index, semfs_mount_state.wal,
                           fuse_path(path), dir, NULL)
               ? 0
               : -EIO;
}

static int semfs_create(const char *path, mode_t mode,
                        struct fuse_file_info *fi)
{
    (void)mode;
    (void)fi;
    return make_node(path, false);
}

static int semfs_mkdir(const char *path, mode_t mode)
{
    (void)mode;
    return make_node(path, true);
}

static int remove_node(const char *path, bool want_dir)
{
    bool is_dir = false;
    if (!exists(path, &is_dir))
        return -ENOENT;
    if (is_dir != want_dir)
        return want_dir ? -ENOTDIR : -EISDIR;
    SfIndexEntry one[1];
    size_t count = 0;
    if (is_dir && (!sf_mount_list(&semfs_mount_state, fuse_path(path), one, 1,
                                  &count) ||
                   count))
        return -ENOTEMPTY;
    return sf_index_remove(semfs_mount_state.index, semfs_mount_state.wal,
                           fuse_path(path), NULL)
               ? 0
               : -EIO;
}

static int semfs_unlink(const char *path)
{
    return remove_node(path, false);
}

static int semfs_rmdir(const char *path)
{
    return remove_node(path, true);
}

#ifdef __APPLE__
#define SEMFS_NOREPLACE 4u // RENAME_EXCL
#else
#define SEMFS_NOREPLACE 1u // RENAME_NOREPLACE
#endif

static int semfs_rename(const char *from, const char *to, unsigned int flags)
{
    bool from_dir = false, to_dir = false;
    if (flags & ~SEMFS_NOREPLACE)
        return -EINVAL;
    if (!exists(from, &from_dir))
        return -ENOENT;
    if (exists(to, &to_dir)) {
        if (flags)
            return -EEXIST;
        if (to_dir != from_dir)
            return to_dir ? -EISDIR : -ENOTDIR;
    }
    bool busy = false;
    if (sf_index_rename(semfs_mount_state.index, semfs_mount_state.wal,
                        fuse_path(from), fuse_path(to), &busy, NULL))
        return 0;
    // Non-empty directories move as copy+delete: EXDEV makes mv do that.
    return busy ? -EXDEV : to_dir ? -ENOTEMPTY : -EIO;
}

static const struct fuse_operations semfs_ops = {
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
};

static void usage(const char *program)
{
    fprintf(stderr, "usage: %s --wal PATH MOUNTPOINT [fuse options]\n",
            program);
}

int main(int argc, char **argv)
{
    const char *wal_path = NULL;
    char *fuse_argv[64];
    int fuse_argc = 0;
    if (argc > 0)
        fuse_argv[fuse_argc++] = argv[0];
    // WAL/index are not thread-safe: force single-threaded FUSE loop.
    fuse_argv[fuse_argc++] = "-s";
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--help")) {
            usage(argv[0]);
            return 0;
        }
        if (!strcmp(argv[i], "--wal")) {
            if (i + 1 >= argc) {
                usage(argv[0]);
                return 2;
            }
            wal_path = argv[++i];
            continue;
        }
        if (fuse_argc >= (int)(sizeof fuse_argv / sizeof fuse_argv[0])) {
            usage(argv[0]);
            return 2;
        }
        fuse_argv[fuse_argc++] = argv[i];
    }
    if (!wal_path || fuse_argc < 3) {
        usage(argv[0]);
        return 2;
    }
    if (!sf_wal_open(&fuse_wal, wal_path, true, true) ||
        !sf_index_load(&fuse_index, &fuse_wal)) {
        fprintf(stderr, "semfs_fuse: failed to open WAL/index\n");
        if (fuse_wal.fd >= 0)
            sf_wal_close(&fuse_wal);
        return 1;
    }
    sf_mount_init(&semfs_mount_state, &fuse_wal, &fuse_index);
    int status = fuse_main(fuse_argc, fuse_argv, &semfs_ops, NULL);
    (void)sf_wal_sync(&fuse_wal);
    sf_wal_close(&fuse_wal);
    return status;
}
