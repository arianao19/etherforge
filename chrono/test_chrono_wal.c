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
#include <unistd.h>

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

int main(void)
{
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
    assert(unlink(path) == 0);
    puts("chrono WAL tests passed");
    return 0;
}
