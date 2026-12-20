#define _POSIX_C_SOURCE 200809L
#include "p9_client.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef _WIN32
#include <io.h>
#endif

#include "monotime.h"

// File system timings for the mount tests, and their 9P checks:
//   bench_mount DIR              the operations through files in DIR
//   bench_mount --p9 SOCK        the same calls straight to semfsd over 9P
//   bench_mount --cat SOCK PATH  print a file read over 9P
//   bench_mount --ls SOCK PATH   print a directory read over 9P
// One "name<TAB>ms" line per operation. Files stay within SF_WAL_VALUE_MAX
// (64 KiB), the largest file semfs stores.
#ifdef _WIN32
#define O_FLAGS O_BINARY
#define make_dir(p) mkdir(p)
#else
#define O_FLAGS 0
#define make_dir(p) mkdir(p, 0755)
#endif

enum { CHUNK = 4096, BIG = 65536, ROUNDS = 16, FILES = 1000 };

static SfP9Client client;
static char block[BIG];
static uint64_t t0;

static void die(const char *what, int err)
{
    fprintf(stderr, "bench_mount: %s: %s\n", what, strerror(err));
    exit(1);
}

static void start(void)
{
    t0 = wb_monotonic_ns();
}

static void lap(const char *name)
{
    printf("%s\t%.1f\n", name, (double)(wb_monotonic_ns() - t0) / 1e6);
    fflush(stdout);
}

static void put(const char *path, size_t len)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_FLAGS, 0644);
    if (fd < 0)
        die(path, errno);
    for (size_t off = 0; off < len; off += CHUNK)
        if (write(fd, block + off, CHUNK) != CHUNK)
            die(path, errno);
    if (close(fd) != 0)
        die(path, errno);
}

static void get(const char *path, size_t len)
{
    char buf[CHUNK];
    int fd = open(path, O_RDONLY | O_FLAGS);
    if (fd < 0)
        die(path, errno);
    size_t total = 0;
    ssize_t n;
    while ((n = read(fd, buf, sizeof buf)) > 0)
        total += (size_t)n;
    if (n < 0 || total != len)
        die(path, n < 0 ? errno : EIO);
    close(fd);
}

static void bench_dir(const char *dir)
{
    char path[4096], many[2048];
    if ((size_t)snprintf(many, sizeof many, "%s/many", dir) >= sizeof many)
        die(dir, ENAMETOOLONG);
    snprintf(path, sizeof path, "%s/big", dir);
    start();
    for (int r = 0; r < ROUNDS; r++)
        put(path, BIG);
    lap("write 16 x 64 KiB, 4 KiB writes");
    start();
    for (int r = 0; r < ROUNDS; r++)
        get(path, BIG);
    lap("read 16 x 64 KiB, 4 KiB reads");
    if (unlink(path) != 0)
        die(path, errno);
    if (make_dir(many) != 0)
        die(many, errno);
    start();
    for (int i = 0; i < FILES; i++) {
        snprintf(path, sizeof path, "%s/f%04d", many, i);
        put(path, CHUNK);
    }
    lap("create+write 1000 x 4 KiB");
    start();
    DIR *d = opendir(many);
    if (!d)
        die(many, errno);
    int count = 0;
    struct dirent *e;
    while ((e = readdir(d)))
        count += e->d_name[0] != '.';
    closedir(d);
    if (count != FILES)
        die("readdir count", EIO);
    lap("readdir 1000 entries");
    start();
    for (int i = 0; i < FILES; i++) {
        struct stat st;
        snprintf(path, sizeof path, "%s/f%04d", many, i);
        if (stat(path, &st) != 0 || st.st_size != CHUNK)
            die(path, errno);
    }
    lap("stat 1000 files");
    start();
    for (int i = 0; i < FILES; i++) {
        snprintf(path, sizeof path, "%s/f%04d", many, i);
        if (unlink(path) != 0)
            die(path, errno);
    }
    lap("delete 1000 files");
    if (rmdir(many) != 0)
        die(many, errno);
}

static void check(const char *what, int rc)
{
    if (rc)
        die(what, -rc);
}

static void check_write(const char *what, int rc, size_t len)
{
    if (rc != (int)len)
        die(what, rc < 0 ? -rc : EIO);
}

static int count_one(void *arg, const char *name, bool is_dir, uint64_t size)
{
    (void)name;
    (void)is_dir;
    (void)size;
    ++*(int *)arg;
    return 0;
}

static int print_one(void *arg, const char *name, bool is_dir, uint64_t size)
{
    (void)arg;
    (void)size;
    printf("%s%s\n", name, is_dir ? "/" : "");
    return 0;
}

static void bench_p9(void)
{
    char path[64];
    static char buf[BIG];
    (void)sf_p9c_unlink(&client, "/bench9p/big");
    (void)sf_p9c_create(&client, "/bench9p", true);
    check("create", sf_p9c_create(&client, "/bench9p/big", false));
    start();
    for (int r = 0; r < ROUNDS; r++) {
        check("truncate", sf_p9c_truncate(&client, "/bench9p/big", 0));
        for (size_t off = 0; off < BIG; off += CHUNK)
            check_write("write",
                        sf_p9c_write(&client, "/bench9p/big", off,
                                     block + off, CHUNK),
                        CHUNK);
    }
    lap("write 16 x 64 KiB, 4 KiB writes");
    start();
    for (int r = 0; r < ROUNDS; r++)
        for (size_t off = 0; off < BIG; off += CHUNK) {
            size_t got = 0;
            check("read", sf_p9c_read(&client, "/bench9p/big", off,
                                      buf + off, CHUNK, &got));
            if (got != CHUNK)
                die("short read", EIO);
        }
    lap("read 16 x 64 KiB, 4 KiB reads");
    check("unlink", sf_p9c_unlink(&client, "/bench9p/big"));
    start();
    for (int i = 0; i < FILES; i++) {
        snprintf(path, sizeof path, "/bench9p/f%04d", i);
        check("create", sf_p9c_create(&client, path, false));
        check_write("write", sf_p9c_write(&client, path, 0, block, CHUNK),
                    CHUNK);
    }
    lap("create+write 1000 x 4 KiB");
    start();
    int count = 0;
    check("readdir", sf_p9c_readdir(&client, "/bench9p", count_one, &count));
    if (count != FILES)
        die("readdir count", EIO);
    lap("readdir 1000 entries");
    start();
    for (int i = 0; i < FILES; i++) {
        bool is_dir;
        uint64_t size;
        snprintf(path, sizeof path, "/bench9p/f%04d", i);
        check("getattr", sf_p9c_getattr(&client, path, &is_dir, &size));
        if (size != CHUNK)
            die("size", EIO);
    }
    lap("stat 1000 files");
    start();
    for (int i = 0; i < FILES; i++) {
        snprintf(path, sizeof path, "/bench9p/f%04d", i);
        check("unlink", sf_p9c_unlink(&client, path));
    }
    lap("delete 1000 files");
    check("rmdir", sf_p9c_rmdir(&client, "/bench9p"));
}

static void connect_to(const char *sock)
{
    sf_p9c_init(&client, sock, 30000);
    check(sock, sf_p9c_connect(&client));
}

int main(int argc, char **argv)
{
#ifdef _WIN32
    _setmode(_fileno(stdout), _O_BINARY); // --cat: bytes as stored
#endif
    for (size_t i = 0; i < sizeof block; i++)
        block[i] = (char)('a' + i % 26);
    if (argc == 2 && argv[1][0] != '-') {
        bench_dir(argv[1]);
        return 0;
    }
    if (argc == 3 && !strcmp(argv[1], "--p9")) {
        connect_to(argv[2]);
        bench_p9();
        return 0;
    }
    if (argc == 4 && !strcmp(argv[1], "--cat")) {
        static char buf[BIG];
        size_t got = 0;
        connect_to(argv[2]);
        check(argv[3],
              sf_p9c_read(&client, argv[3], 0, buf, sizeof buf, &got));
        fwrite(buf, 1, got, stdout);
        return 0;
    }
    if (argc == 4 && !strcmp(argv[1], "--ls")) {
        connect_to(argv[2]);
        check(argv[3], sf_p9c_readdir(&client, argv[3], print_one, NULL));
        return 0;
    }
    fprintf(stderr, "usage: bench_mount DIR | --p9 SOCK | --cat SOCK PATH | "
                    "--ls SOCK PATH\n");
    return 2;
}
