#define _XOPEN_SOURCE 700 // S_IFREG/S_IFDIR are XSI; glibc hides them otherwise
#define _DARWIN_C_SOURCE  // macFUSE headers need non-POSIX Darwin types
#if defined(SEMFS_FUSE26) && !defined(__OpenBSD__)
// pkgsrc fuse 2.9: only the FUSE 2.6 API.
#define FUSE_USE_VERSION 26
#else
#define FUSE_USE_VERSION 31
#endif
#ifdef _WIN32
// WinFsp's FUSE3 layer (-I WinFsp/inc/fuse3). Its DLL is not on PATH, so the
// header's hooks turn each entry point into a pointer that main loads.
#define FSP_FUSE_API extern
#define FSP_FUSE_API_NAME(n) (*n##_ptr)
#define FSP_FUSE_API_CALL(n) (*n##_ptr)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif
#include "p9_client.h"

#include <errno.h>
#include <fcntl.h>
#include <fuse.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef _WIN32
// WinFsp's types, not the CRT's. The owner is the mounting user (uid=-1).
#undef stat // msvcrt headers make it a macro
#define stat fuse_stat
#define off_t fuse_off_t
#define mode_t fuse_mode_t
#define nlink_t fuse_nlink_t
#define uid_t fuse_uid_t
#define gid_t fuse_gid_t
#define timespec fuse_timespec
#define getuid() 0
#define getgid() 0
#undef S_IFDIR
#undef S_IFREG
#define S_IFDIR 0040000
#define S_IFREG 0100000
#endif

// semfsd is the only writer of its WAL; this mount is one of its 9P clients.
static SfP9Client client;
// --cache-timeout: seconds the kernel may keep names and attributes.
static double cache_timeout;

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

#if defined(__OpenBSD__) || defined(SEMFS_FUSE26)
// FUSE 2.6 API (OpenBSD base libfuse, pkgsrc fuse): a four-argument filler,
// no fuse_file_info or flags on several calls, no fuse_config (wrappers).
#define FILL(filler, buf, name, st) (filler)(buf, name, st, 0)
#else
#define FILL(filler, buf, name, st) (filler)(buf, name, st, 0, 0)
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

// NetBSD truncates before open(O_TRUNC): keep that truncate staged until the
// open or the next call, so a kill before close leaves the old version.
static uint32_t pending_trunc;
static bool pending_getattr_seen;
static char pending_trunc_path[SF_P9_PATH_MAX];
static int pending_commit(void)
{
    if (!pending_trunc)
        return 0;
    uint32_t handle = pending_trunc;
    pending_trunc = 0;
    pending_getattr_seen = false;
    pending_trunc_path[0] = '\0';
    int rc = sf_p9c_sync_handle(&client, handle);
    int done = sf_p9c_clunk_handle(&client, handle);
    if (rc == -EBADF || rc == -ENOTCONN)
        rc = 0;
    if (done == -EBADF || done == -ENOTCONN)
        done = 0;
    return rc ? rc : done;
}
static int semfs_getattr(const char *path, SemfsAttr *st,
                         struct fuse_file_info *fi)
{
    (void)fi;
    // FUSE asks for attrs once to answer SETATTR before the matching open
    // arrives; a later getattr means a standalone truncate, so commit it.
    if (pending_trunc) {
        if (pending_getattr_seen) {
            int pending = pending_commit();
            if (pending)
                return pending;
        } else {
            pending_getattr_seen = true;
        }
    }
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
    // Attributes with the name: WinFsp asks getattr for each entry otherwise.
    FillArg *fill = arg;
    SemfsAttr st;
    set_attr(&st, is_dir, size);
    return FILL(fill->filler, fill->buf, name, &st);
}

static int list_dir(const char *path, void *buf, SemfsFillDir filler)
{
    int pending = pending_commit();
    if (pending)
        return pending;
    // Offset 0 to filler: kernel gets the whole listing in one call, no resume.
    if (FILL(filler, buf, ".", NULL) || FILL(filler, buf, "..", NULL))
        return 0;
    FillArg fill = {buf, filler};
    return sf_p9c_readdir(&client, fuse_path(path), fill_one, &fill);
}

// Handles written since their last commit (fid < 64; one thread, -s). A
// shell's `> file` closes a dup of the O_TRUNC fd before writing, and that
// close's flush must not commit the empty file as its own version.
static uint64_t written;
#define FH_BIT(fh) (UINT64_C(1) << ((fh) & 63u))
#ifdef __NetBSD__
// Open handle by path: a path truncate from FUSE (size updates and O_TRUNC)
// goes through that handle's fid and stays staged until it commits.
static uint32_t open_handles[64];
static char open_paths[64][SF_P9_PATH_MAX];
static void track_open(uint32_t handle, const char *path)
{
    size_t slot = handle & 63u;
    size_t len = strlen(path);
    open_handles[slot] = len < sizeof open_paths[slot] ? handle : 0;
    if (open_handles[slot])
        memcpy(open_paths[slot], path, len + 1);
}
static void track_close(uint32_t handle)
{
    if (open_handles[handle & 63u] == handle)
        open_handles[handle & 63u] = 0;
}
static uint32_t find_open(const char *path)
{
    for (unsigned i = 0; i < 64; i++)
        if (open_handles[i] && !strcmp(open_paths[i], path))
            return open_handles[i];
    return 0;
}
// from now names nothing (to is NULL) or its file is at to, replacing that.
static void track_move(const char *from, const char *to)
{
    if (to && !strcmp(from, to))
        return;
    for (unsigned i = 0; i < 64; i++) {
        if (!open_handles[i])
            continue;
        if (to && !strcmp(open_paths[i], to))
            open_handles[i] = 0;
        else if (to && !strcmp(open_paths[i], from))
            track_open(open_handles[i], to);
        else if (!strcmp(open_paths[i], from))
            open_handles[i] = 0;
    }
}
#else
#define track_open(handle, path) ((void)0)
#define track_close(handle) ((void)0)
#define track_move(from, to) ((void)0)
#endif

static int semfs_open(const char *path, struct fuse_file_info *fi)
{
    fi->direct_io = 1; // WinFsp ignores fuse_config's
    if (pending_trunc && (fi->flags & O_TRUNC) &&
        !strcmp(fuse_path(path), pending_trunc_path)) {
        fi->fh = pending_trunc;
        pending_trunc = 0;
        pending_getattr_seen = false;
        pending_trunc_path[0] = '\0';
        written &= ~FH_BIT(fi->fh);
        track_open(fi->fh, fuse_path(path));
        return 0;
    }
    int rc = pending_commit();
    if (rc)
        return rc;
    uint32_t handle = 0;
    rc = sf_p9c_open_handle(&client, fuse_path(path), fi->flags, &handle);
    if (!rc) {
        fi->fh = handle;
        written &= ~FH_BIT(handle);
        track_open(handle, fuse_path(path));
    }
    return rc;
}

static int semfs_read(const char *path, char *buf, size_t size, off_t offset,
                      struct fuse_file_info *fi)
{
    int pending = pending_commit();
    if (pending)
        return pending;
    if (offset < 0)
        return -EINVAL;
    if (size > INT_MAX)
        size = INT_MAX;
    size_t got = 0;
    int rc = fi && fi->fh
                 ? sf_p9c_read_handle(&client, (uint32_t)fi->fh,
                                      (uint64_t)offset, buf, size, &got)
                 : sf_p9c_read(&client, fuse_path(path), (uint64_t)offset, buf,
                               size, &got);
    return rc ? rc : (int)got;
}

static int semfs_write(const char *path, const char *buf, size_t size,
                       off_t offset, struct fuse_file_info *fi)
{
    int pending = pending_commit();
    if (pending)
        return pending;
    if (offset < 0)
        return -EINVAL;
    // The kernel appends at the size it last saw; another client may have
    // written since. Only Linux passes O_APPEND here. Two mounts appending at once can still overlap.
    bool is_dir = false;
    uint64_t end = 0;
    if (fi && (fi->flags & O_APPEND) &&
        !sf_p9c_getattr(&client, fuse_path(path), &is_dir, &end) &&
        end <= SF_FILE_MAX)
        offset = (off_t)end;
    if ((uint64_t)offset > SF_FILE_MAX ||
        size > SF_FILE_MAX - (uint64_t)offset)
        return -EFBIG;
    if (!fi || !fi->fh)
        return sf_p9c_write(&client, fuse_path(path), (uint64_t)offset, buf,
                            size);
    int rc = sf_p9c_write_handle(&client, (uint32_t)fi->fh, (uint64_t)offset,
                                 buf, size);
    if (rc > 0)
        written |= FH_BIT(fi->fh);
    return rc;
}

static int semfs_truncate(const char *path, off_t size,
                          struct fuse_file_info *fi)
{
    if (size < 0)
        return -EINVAL;
    if ((uint64_t)size > SF_FILE_MAX)
        return -EFBIG;
    int pending = pending_commit();
    if (pending)
        return pending;
    if (fi && fi->fh)
        return sf_p9c_truncate_handle(&client, (uint32_t)fi->fh,
                                      (uint64_t)size);
    const char *p = fuse_path(path);
#ifdef __NetBSD__
    // Only NetBSD sends path truncates around writes and before O_TRUNC
    // opens; elsewhere a path truncate commits at once as before.
    uint32_t open = find_open(p);
    if (open)
        return sf_p9c_truncate_handle(&client, open, (uint64_t)size);
    if (size == 0) {
        size_t len = strlen(p);
        if (len >= sizeof pending_trunc_path)
            return -ENAMETOOLONG;
        uint32_t handle = 0;
        int rc = sf_p9c_open_handle(&client, p, O_RDWR, &handle);
        if (rc)
            return rc;
        rc = sf_p9c_truncate_handle(&client, handle, 0);
        if (rc) {
            (void)sf_p9c_clunk_handle(&client, handle);
            return rc;
        }
        pending_trunc = handle;
        pending_getattr_seen = false;
        memcpy(pending_trunc_path, p, len + 1);
        return 0;
    }
#endif
    return sf_p9c_truncate(&client, p, (uint64_t)size);
}

// A handle that wrote nothing since its last commit keeps a staged truncate
// for its next write's flush, fsync or release.
static int semfs_flush(const char *path, struct fuse_file_info *fi)
{
    (void)path;
    int pending = pending_commit();
    if (pending)
        return pending;
    if (!fi || !fi->fh || !(written & FH_BIT(fi->fh)))
        return 0;
    int rc = sf_p9c_sync_handle(&client, (uint32_t)fi->fh);
    if (!rc)
        written &= ~FH_BIT(fi->fh);
    return rc;
}

static int semfs_fsync(const char *path, int datasync,
                       struct fuse_file_info *fi)
{
    (void)path;
    (void)datasync;
    int pending = pending_commit();
    if (pending)
        return pending;
    if (!fi || !fi->fh)
        return 0;
    int rc = sf_p9c_sync_handle(&client, (uint32_t)fi->fh);
    if (!rc)
        written &= ~FH_BIT(fi->fh);
    return rc;
}

static int semfs_release(const char *path, struct fuse_file_info *fi)
{
    (void)path;
    int pending = pending_commit();
    if (!fi || !fi->fh)
        return pending;
    uint32_t handle = (uint32_t)fi->fh;
    int rc = sf_p9c_clunk_handle(&client, handle);
    track_close(handle);
    written &= ~FH_BIT(fi->fh);
    fi->fh = 0;
    return pending ? pending : rc;
}

static int exists(const char *path)
{
    int pending = pending_commit();
    if (pending)
        return pending;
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
    fi->direct_io = 1;
    int rc = pending_commit();
    if (rc)
        return rc;
    rc = sf_p9c_create(&client, fuse_path(path), false);
    bool made = !rc;
#ifdef __linux__
    // Another client made it after the kernel's lookup: open that one. The
    // BSDs send made-up flags here, without the caller's O_EXCL.
    if (rc == -EEXIST && (fi->flags & (O_CREAT | O_EXCL)) == O_CREAT)
        rc = 0;
#endif
    if (rc)
        return rc;
    uint32_t handle = 0;
    rc = sf_p9c_open_handle(&client, fuse_path(path),
                            fi->flags ? fi->flags : O_WRONLY, &handle);
    if (!rc) {
        fi->fh = handle;
        written &= ~FH_BIT(handle);
        track_open(handle, fuse_path(path));
    } else if (rc == -EMFILE && made) {
        (void)sf_p9c_unlink(&client, fuse_path(path));
    }
    return rc;
}

static int semfs_mkdir(const char *path, mode_t mode)
{
    (void)mode;
    int rc = pending_commit();
    return rc ? rc : sf_p9c_create(&client, fuse_path(path), true);
}

static int semfs_unlink(const char *path)
{
    int rc = pending_commit();
    if (!rc)
        rc = sf_p9c_unlink(&client, fuse_path(path));
    if (!rc)
        track_move(fuse_path(path), NULL);
    return rc;
}

static int semfs_rmdir(const char *path)
{
    int rc = pending_commit();
    return rc ? rc : sf_p9c_rmdir(&client, fuse_path(path));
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
    int rc = pending_commit();
    if (!rc)
        rc = sf_p9c_rename(&client, fuse_path(from), fuse_path(to),
                           flags != 0);
    if (!rc)
        track_move(fuse_path(from), fuse_path(to));
    return rc;
}

#if defined(__OpenBSD__) || defined(SEMFS_FUSE26)
static int getattr26(const char *path, struct stat *st)
{
    return semfs_getattr(path, st, NULL);
}

static int readdir26(const char *path, void *buf, fuse_fill_dir_t filler,
                     off_t offset, struct fuse_file_info *fi)
{
    (void)offset;
    (void)fi;
    return list_dir(path, buf, filler);
}

static int truncate26(const char *path, off_t size)
{
    return semfs_truncate(path, size, NULL);
}

static int utimens26(const char *path, const struct timespec tv[2])
{
    return semfs_utimens(path, tv, NULL);
}

static int chmod26(const char *path, mode_t mode)
{
    return semfs_chmod(path, mode, NULL);
}

static int chown26(const char *path, uid_t uid, gid_t gid)
{
    return semfs_chown(path, uid, gid, NULL);
}

// OpenBSD's fusefs creates files through mknod; there is no create call.
static int mknod26(const char *path, mode_t mode, dev_t dev)
{
    (void)dev;
    int rc = pending_commit();
    if (rc)
        return rc;
    return S_ISREG(mode) ? sf_p9c_create(&client, fuse_path(path), false)
                         : -EPERM;
}

static int rename26(const char *from, const char *to)
{
    return semfs_rename(from, to, 0);
}

static const struct fuse_operations semfs_ops = {
    .getattr = getattr26,
    .readdir = readdir26,
    .open = semfs_open,
    .read = semfs_read,
    .write = semfs_write,
    .flush = semfs_flush,
    .fsync = semfs_fsync,
    .release = semfs_release,
    .truncate = truncate26,
    .utimens = utimens26,
    .create = semfs_create,
    .mknod = mknod26,
    .mkdir = semfs_mkdir,
    .unlink = semfs_unlink,
    .rmdir = semfs_rmdir,
    .rename = rename26,
    .chmod = chmod26,
    .chown = chown26,
};
#else
static int semfs_readdir(const char *path, void *buf, SemfsFillDir filler,
                         off_t offset, struct fuse_file_info *fi,
                         enum fuse_readdir_flags flags)
{
    (void)offset;
    (void)fi;
    (void)flags;
    return list_dir(path, buf, filler);
}

// No data cache: a write is acknowledged only after its Rwrite, as with v9fs
// cache=none. Names and attributes are kept for --cache-timeout (default 0:
// another node's change shows on the next call); the kernel updates them
// for this mount's own changes. A missing name is never cached.
static void *semfs_init(struct fuse_conn_info *conn, struct fuse_config *cfg)
{
#ifdef _WIN32
    conn->want |= FUSE_CAP_READDIRPLUS; // take fill_one's attributes
#else
    (void)conn;
#endif
    cfg->entry_timeout = cache_timeout;
    cfg->negative_timeout = 0;
    cfg->attr_timeout = cache_timeout;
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
    .flush = semfs_flush,
    .fsync = semfs_fsync,
    .release = semfs_release,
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
#endif

#ifdef _WIN32
__typeof__(fsp_fuse3_main_real_ptr) fsp_fuse3_main_real_ptr;

// The DLL in the install directory WinFsp's installer records, as FspLoad
// in winfsp.h finds it.
static bool load_winfsp(void)
{
#if defined(__aarch64__)
    static const wchar_t dll[] = L"bin\\winfsp-a64.dll";
#elif defined(_WIN64)
    static const wchar_t dll[] = L"bin\\winfsp-x64.dll";
#else
    static const wchar_t dll[] = L"bin\\winfsp-x86.dll";
#endif
    wchar_t path[MAX_PATH];
    DWORD type = 0, size = sizeof path - sizeof dll;
    HKEY key;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"Software\\WinFsp", 0,
                      KEY_READ | KEY_WOW64_32KEY, &key) != ERROR_SUCCESS)
        return false;
    LONG rc = RegQueryValueExW(key, L"InstallDir", NULL, &type,
                               (BYTE *)path, &size);
    RegCloseKey(key);
    if (rc != ERROR_SUCCESS || type != REG_SZ || size < sizeof(wchar_t))
        return false;
    size_t len = size / sizeof(wchar_t);
    if (path[len - 1] == L'\0')
        len--;
    memcpy(path + len, dll, sizeof dll);
    HMODULE lib = LoadLibraryW(path);
    if (!lib)
        return false;
    fsp_fuse3_main_real_ptr = (__typeof__(fsp_fuse3_main_real_ptr))(
        void (*)(void))GetProcAddress(lib, "fsp_fuse3_main_real");
    return fsp_fuse3_main_real_ptr != NULL;
}
#endif

static void usage(const char *program)
{
    fprintf(stderr,
            "usage: %s --socket PATH [--cache-timeout SECONDS] MOUNTPOINT "
            "[fuse options]\n",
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
#ifdef _WIN32
    // -s is not enough: WinFsp still starts several dispatcher threads.
    // FileInfoTimeout: the attribute cache, as semfs_init's timeouts.
    static char win_opts[96];
    fuse_argv[fuse_argc++] = "-o";
    fuse_argv[fuse_argc++] = win_opts;
#endif
    const int fixed = fuse_argc;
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
        if (!strcmp(argv[i], "--cache-timeout")) {
            char *end = NULL;
            if (i + 1 < argc)
                cache_timeout = strtod(argv[++i], &end);
            if (!end || end == argv[i] || *end || !(cache_timeout >= 0) ||
                cache_timeout > 3600) {
                usage(argv[0]);
                return 2;
            }
            continue;
        }
        if (fuse_argc >= (int)(sizeof fuse_argv / sizeof fuse_argv[0])) {
            usage(argv[0]);
            return 2;
        }
        fuse_argv[fuse_argc++] = argv[i];
    }
    if (!socket_path || fuse_argc <= fixed) {
        usage(argv[0]);
        return 2;
    }
#if defined(SEMFS_FUSE26) && !defined(__OpenBSD__)
    // FUSE 26 has no fuse_config: pass the cache timeouts as mount options.
    static char cache_opts[160];
    snprintf(cache_opts, sizeof cache_opts,
             "entry_timeout=%.3f,attr_timeout=%.3f,negative_timeout=0,"
             "direct_io",
             cache_timeout, cache_timeout);
    if (fuse_argc + 2 >= (int)(sizeof fuse_argv / sizeof fuse_argv[0])) {
        usage(argv[0]);
        return 2;
    }
    fuse_argv[fuse_argc++] = "-o";
    fuse_argv[fuse_argc++] = cache_opts;
#endif
    // Below macFUSE's default 60 s daemon timeout: a hung semfsd fails calls.
#ifdef _WIN32
    snprintf(win_opts, sizeof win_opts,
             "ThreadCount=1,FileInfoTimeout=%u,uid=-1,gid=-1",
             (unsigned)(cache_timeout * 1000));
    if (!load_winfsp()) {
        fprintf(stderr, "semfs_fuse: WinFsp is not installed\n");
        return 1;
    }
#endif
#ifdef __NetBSD__
    // pkgsrc fuse's perfuse_open asks for 2 MiB socket buffers, above the
    // default kern.sbmax (256 KiB); on failure it keeps NetBSD's 8 KiB
    // default, too small for a 128 KiB FUSE reply. 192 KiB fits.
    (void)setenv("PERFUSE_BUFSIZE", "196608", 0);
#endif
    sf_p9c_init(&client, socket_path, 30000);
    int rc = sf_p9c_connect(&client);
    if (rc) {
        fprintf(stderr, "semfs_fuse: cannot reach semfsd at %s: %s\n",
                socket_path, strerror(-rc));
        return 1;
    }
    int status = fuse_main(fuse_argc, fuse_argv, &semfs_ops, NULL);
    (void)pending_commit();
    sf_p9c_close(&client);
    return status;
}
