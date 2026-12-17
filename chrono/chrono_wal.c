#include "chrono_wal.h"

#include "index.h"
#include "wal.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

// One run is one file, so a single WAL record: atomic, and one index slot.
bool chrono_wal_write(const char *path, const ChronoRing *ring, uint32_t pid,
                      uint64_t started)
{
    static char text[8 * 192];
    size_t used = 0, count = ring ? chrono_ring_count(ring) : 0;
    if (!path || !ring || !count)
        return false;
    for (size_t i = 0; i < count; i++) {
        const ChronoEvent *event = chrono_ring_at(ring, i);
        if (!event || sizeof text - used < 192 ||
            !chrono_format_event(event, text + used, sizeof text - used))
            return false;
        used += strlen(text + used);
        text[used++] = '\n';
    }
    static SfIndex index;
    SfWal wal;
    if (!sf_wal_open(&wal, path, true, true))
        return false;
    bool ok = sf_index_load(&index, &wal);
    // <start>-<pid> sorts by time; a reused pid in the same second gets .N.
    char key[64];
    int len = 0;
    for (unsigned n = 0; ok && n < 1000; n++) {
        len = n ? snprintf(key, sizeof key, "p/chrono/%" PRIu64 "-%" PRIu32
                                            ".%u", started, pid, n)
                : snprintf(key, sizeof key, "p/chrono/%" PRIu64 "-%" PRIu32,
                           started, pid);
        const uint8_t *old;
        size_t old_len;
        if (!sf_index_lookup(&index, key + 1, &old, &old_len)) // path: no 'p'
            break;
        len = 0;
    }
    ok = ok && len > 0 &&
         sf_index_commit(&index, &wal, SF_WAL_PUT, (const uint8_t *)key,
                         (size_t)len, (const uint8_t *)text, used, NULL) &&
         sf_wal_sync(&wal);
    if (!sf_wal_close(&wal))
        ok = false;
    return ok;
}
