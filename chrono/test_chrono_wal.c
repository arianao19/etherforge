#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700 // glibc < 2.12 shows pread/mkstemp only with XSI
#include "chrono_wal.h"

#include "index.h"
#include "wal.h"

#undef NDEBUG // checks have side effects: never compile them out
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include "os.h"
#else
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

static void fresh_file(char *path)
{
    strcpy(path, "/tmp/chrono-wal-XXXXXX");
    int fd = mkstemp(path);
    assert(fd >= 0);
    assert(close(fd) == 0);
    assert(unlink(path) == 0);
}

// The run is one file: every event formatted, one per line.
static void check_run(const SfIndex *index, const ChronoRing *ring,
                      const char *path)
{
    char expected[4 * 192];
    size_t used = 0;
    for (size_t i = 0; i < chrono_ring_count(ring); i++) {
        assert(chrono_format_event(chrono_ring_at(ring, i), expected + used,
                                   sizeof expected - used));
        used += strlen(expected + used);
        expected[used++] = '\n';
    }
    const uint8_t *value = NULL;
    size_t value_len = 0;
    assert(sf_index_lookup(index, path, &value, &value_len));
    assert(value_len == used && !memcmp(value, expected, used));
}

static bool name_is(const SfIndexEntry *entry, const char *name)
{
    return entry->name_len == strlen(name) &&
           !memcmp(entry->name, name, entry->name_len);
}

int main(int argc, char **argv)
{
#ifdef _WIN32
    // The holder below: no fork, so this program runs again for it, with the
    // pipes as its stdin and stdout.
    if (argc == 3 && !strcmp(argv[1], "--hold")) {
        SfWal held_wal;
        char c = 0;
        bool held = sf_wal_open(&held_wal, argv[2], false, false);
        if (write(STDOUT_FILENO, &held, 1) != 1 ||
            read(STDIN_FILENO, &c, 1) != 1)
            return 1;
        return held && sf_wal_close(&held_wal) ? 0 : 1;
    }
#else
    (void)argc, (void)argv;
#endif
    char path[64];
    fresh_file(path);
    ChronoEvent storage[4];
    ChronoRing ring;
    assert(chrono_ring_init(&ring, storage, 4));
    assert(!chrono_wal_write(path, &ring, 42, 1700000000)); // nothing to log
    assert(chrono_record(&ring, 100, CHRONO_START, 42, 0, 0, 0));
    assert(chrono_record(&ring, 200, CHRONO_EXIT, 42, 0, 300, 0));
    assert(chrono_record(&ring, 200, CHRONO_RESOURCE, 42, 700, 12345, 456));
    assert(!chrono_wal_write(NULL, &ring, 42, 1700000000));
    assert(!chrono_wal_write(path, NULL, 42, 1700000000));
    assert(!chrono_wal_write("/nonexistent-dir/chrono.wal", &ring, 42,
                             1700000000));
    assert(chrono_wal_write(path, &ring, 42, 1700000000));
    // pid reused within the same second: a new file, the first is kept.
    assert(chrono_wal_write(path, &ring, 42, 1700000000));
    assert(chrono_wal_write(path, &ring, 7, 1600000000));

    SfWal wal;
    static SfIndex index;
    for (int pass = 0; pass < 2; pass++) { // live, then replayed from disk
        assert(sf_wal_open(&wal, path, false, false));
        assert(sf_index_load(&index, &wal));
        check_run(&index, &ring, "/chrono/1700000000-42");
        check_run(&index, &ring, "/chrono/1700000000-42.1");
        check_run(&index, &ring, "/chrono/1600000000-7");
        SfIndexEntry entries[4];
        size_t count = 0;
        assert(sf_index_list(&index, "/chrono", entries, 4, &count) &&
               count == 3);
        // Names start with the Unix time: listing order is run order.
        assert(name_is(&entries[0], "1600000000-7") &&
               name_is(&entries[1], "1700000000-42") &&
               name_is(&entries[2], "1700000000-42.1"));
        assert(entries[0].type == SF_INDEX_FILE);
        assert(sf_wal_close(&wal));
    }

    // Another process (e.g. semfsd) holds the WAL: the write fails closed and
    // leaves the WAL as it was; once released, the next run is stored.
    int ready[2], done[2];
    assert(pipe(ready) == 0 && pipe(done) == 0);
#ifdef _WIN32
    char *again[] = {"test_chrono_wal", "--hold", path, NULL};
    pid_t holder = os_spawn(os_self(), again, done[0], ready[1], -1);
    assert(holder >= 0);
#else
    pid_t holder = fork();
    assert(holder >= 0);
    if (!holder) {
        char c = 0;
        bool held = sf_wal_open(&wal, path, false, false);
        if (write(ready[1], &held, 1) != 1 || read(done[0], &c, 1) != 1)
            _exit(1);
        _exit(held && sf_wal_close(&wal) ? 0 : 1);
    }
#endif
    bool held = false;
    assert(read(ready[0], &held, 1) == 1 && held);
    assert(!chrono_wal_write(path, &ring, 9, 1700000000));
    assert(write(done[1], "x", 1) == 1);
    int status = 0;
    assert(waitpid(holder, &status, 0) == holder && WIFEXITED(status) &&
           WEXITSTATUS(status) == 0);
    close(ready[0]);
    close(ready[1]);
    close(done[0]);
    close(done[1]);
    assert(sf_wal_open(&wal, path, false, false) && sf_index_load(&index, &wal));
    const uint8_t *value = NULL;
    size_t value_len = 0;
    assert(!sf_index_lookup(&index, "/chrono/1700000000-9", &value, &value_len));
    assert(sf_wal_close(&wal));
    assert(chrono_wal_write(path, &ring, 9, 1700000000));

    // The text buffer always fits the CLI's eight events at full width; a
    // bigger ring that does not fit is refused, not truncated.
    ChronoEvent wide_storage[16];
    ChronoRing wide;
    assert(chrono_ring_init(&wide, wide_storage, 16));
    for (unsigned i = 0; i < 16; i++)
        assert(chrono_record(&wide, UINT64_MAX, CHRONO_RESOURCE, UINT32_MAX,
                             UINT64_MAX, UINT64_MAX, UINT64_MAX));
    assert(!chrono_wal_write(path, &wide, 9, 1700000001));
    for (unsigned i = 0; i < 16; i++)
        wide_storage[i].seq = UINT64_MAX;
    wide.count = 8;
    assert(chrono_wal_write(path, &wide, 9, 1700000001));

    assert(unlink(path) == 0);

    // A pid reused 1000 times in one second: names .1 to .999 are used,
    // then the run is refused rather than written over an older one.
    fresh_file(path);
    assert(sf_wal_open(&wal, path, true, true) && sf_index_load(&index, &wal));
    char key[64];
    for (unsigned n = 0; n < 999; n++) {
        int len = n ? snprintf(key, sizeof key, "p/chrono/5-1.%u", n)
                    : snprintf(key, sizeof key, "p/chrono/5-1");
        assert(sf_index_commit(&index, &wal, SF_WAL_PUT, (const uint8_t *)key,
                               (size_t)len, (const uint8_t *)"x", 1, NULL));
    }
    assert(sf_wal_close(&wal));
    assert(chrono_wal_write(path, &ring, 1, 5)); // the last free name, .999
    assert(!chrono_wal_write(path, &ring, 1, 5));
    assert(sf_wal_open(&wal, path, false, false) && sf_index_load(&index, &wal));
    check_run(&index, &ring, "/chrono/5-1.999");
    assert(sf_index_lookup(&index, "/chrono/5-1.998", &value, &value_len) &&
           value_len == 1);
    assert(sf_wal_close(&wal));
    assert(unlink(path) == 0);
    puts("chrono WAL tests passed");
    return 0;
}
