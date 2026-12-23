// The FUSE operations against a real semfsd, called directly: the kernel's
// lookup races and its made-up open flags cannot be timed through a mount.
#undef NDEBUG

#define main semfs_fuse_main
#include "semfs_fuse.c"
#undef main

#include <assert.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>

static SfP9Client other; // another client of the same semfsd

static bool holds(const char *path, const char *text)
{
    char got[64];
    size_t len = 0;
    return !sf_p9c_read(&other, path, 0, got, sizeof got, &len) &&
           len == strlen(text) && !memcmp(got, text, len);
}

static int put(const char *path, struct fuse_file_info *fi, const char *text,
               off_t offset)
{
    return semfs_write(path, text, strlen(text), offset, fi);
}

static int create(const char *path, struct fuse_file_info *fi, int flags)
{
    memset(fi, 0, sizeof *fi);
    fi->flags = flags;
    return semfs_create(path, 0644, fi);
}

// Another client made the file between the kernel's lookup and its create.
static void test_create_race(void)
{
    // Linux passes the caller's flags; FreeBSD and NetBSD always send the
    // second and the third.
    static const int flags[] = {O_CREAT | O_EXCL | O_RDWR, O_CREAT | O_RDWR,
                                O_CREAT | O_TRUNC | O_RDWR};
    for (unsigned i = 0; i < 3; i++) {
        char path[16];
        snprintf(path, sizeof path, "/race%u", i);
        assert(!sf_p9c_create(&other, path, false) &&
               sf_p9c_write(&other, path, 0, "owner", 5) == 5);
        struct fuse_file_info fi;
        int rc = create(path, &fi, flags[i]);
#ifdef __linux__
        assert(rc == (i ? 0 : -EEXIST));
        assert(rc || !semfs_release(path, &fi));
        if (i == 2)
            continue; // the caller asked for O_TRUNC
#else
        assert(rc == -EEXIST);
#endif
        assert(holds(path, "owner"));
    }
}

static void test_append(void)
{
    struct fuse_file_info fi;
    assert(!create("/log", &fi, O_CREAT | O_EXCL | O_RDWR));
    fi.flags = O_RDWR | O_APPEND;
    assert(put("/log", &fi, "one,", 0) == 4 && !semfs_flush("/log", &fi));
    assert(sf_p9c_write(&other, "/log", 4, "other,", 6) == 6);
    assert(put("/log", &fi, "two,", 4) == 4); // the offset is out of date
    assert(!semfs_release("/log", &fi) && holds("/log", "one,other,two,"));
}

// No free handle: a create leaves no new file, and no old one is removed.
static void test_no_handle(void)
{
    static struct fuse_file_info open_files[1024];
    unsigned count = 0;
    for (; count < 1024; count++) {
        open_files[count].flags = O_RDWR;
        if (semfs_open("/log", &open_files[count]))
            break;
    }
    assert(count && count < 1024);
    struct fuse_file_info fi;
    bool is_dir;
    uint64_t size;
    assert(create("/new", &fi, O_CREAT | O_EXCL | O_RDWR) == -EMFILE);
    assert(sf_p9c_getattr(&other, "/new", &is_dir, &size) == -ENOENT);
    assert(create("/race0", &fi, O_CREAT | O_RDWR) < 0);
    assert(holds("/race0", "owner"));
    while (count--)
        assert(!semfs_release("/log", &open_files[count]));
}

int main(void)
{
    char dir[] = "/tmp/semfs-ops-XXXXXX", wal[64], sock[64];
    assert(mkdtemp(dir));
    snprintf(wal, sizeof wal, "%s/wal", dir);
    snprintf(sock, sizeof sock, "%s/sock", dir);
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        alarm(60); // survives execl: an aborted test leaves no daemon
        execl("./semfsd", "semfsd", "--wal", wal, "--socket", sock,
              (char *)NULL);
        _exit(127);
    }
    struct stat st;
    struct timespec tick = {0, 10000000};
    for (unsigned i = 0; i < 500 && stat(sock, &st); i++)
        nanosleep(&tick, NULL);
    sf_p9c_init(&client, sock, 5000);
    sf_p9c_init(&other, sock, 5000);
    assert(!sf_p9c_connect(&client) && !sf_p9c_connect(&other));
    test_create_race();
    test_append();
    test_no_handle();
    int status = 0;
    assert(!kill(pid, SIGTERM) && waitpid(pid, &status, 0) == pid && !status);
    assert(!unlink(wal) && !rmdir(dir));
    puts("fuse ops tests passed");
    return 0;
}
