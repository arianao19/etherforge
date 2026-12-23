// Power-loss check, run by hand on a machine (or VM) whose power is cut.
//   test_powerloss write WAL        prints each write's number once
//                                   sf_index_write returned; after 20000
//                                   writes (80 MB of WAL) it waits
//   test_powerloss check WAL LAST   after the power cut and reboot
// Keep the printed numbers off the machine (ssh, serial). LAST is the highest
// one that arrived. Every file must hold one whole write, not older than the
// last write to it that was reported. Writes after LAST may or may not be
// there: their reports can be lost with the power.
#include "index.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum { FILES = 200, SIZE = 4096, WRITES = 20000 };

static void fill(uint8_t *buf, uint64_t n)
{
    memset(buf, 0, SIZE);
    int len = snprintf((char *)buf, SIZE, "write %" PRIu64 " ", n);
    for (int k = len; k < SIZE; k++)
        buf[k] = (uint8_t)(n * 31 + (uint64_t)k);
}

int main(int argc, char **argv)
{
    static SfIndex index;
    static uint8_t buf[SIZE];
    SfWal wal;
    char path[16];
    bool writing = argc == 3 && !strcmp(argv[1], "write");
    char *end = NULL;
    uint64_t last = 0, newest = 0;
    if (argc == 4 && !strcmp(argv[1], "check") && argv[3][0] >= '1' &&
        argv[3][0] <= '9')
        last = strtoull(argv[3], &end, 10);
    if ((!writing && (!last || *end || last > WRITES)) ||
        !sf_wal_open(&wal, argv[2], writing, true) ||
        !sf_index_load(&index, &wal)) {
        fprintf(stderr, "usage: test_powerloss write WAL | check WAL LAST\n");
        return 2;
    }
    if (writing) {
        for (uint64_t n = 1; n <= WRITES; n++) {
            snprintf(path, sizeof path, "/f%03u", (unsigned)(n % FILES));
            fill(buf, n);
            if (!sf_index_write(&index, &wal, path, 0, buf, SIZE, NULL))
                return 1;
            printf("%" PRIu64 "\n", n);
            fflush(stdout);
        }
        for (;;)
            sleep(60); // until the power is cut
    }
    unsigned missing = 0;
    for (unsigned f = 0; f < FILES; f++) {
        // The last reported write to this file.
        uint64_t want = last >= f ? last - (last - f) % FILES : 0;
        snprintf(path, sizeof path, "/f%03u", f);
        const uint8_t *value;
        size_t len;
        if (!sf_index_lookup(&index, path, &value, &len)) {
            if (want) {
                printf("FAIL %s: missing, write %" PRIu64 " was reported\n",
                       path, want);
                return 1;
            }
            missing++;
            continue;
        }
        uint64_t n = 0;
        if (len != SIZE || sscanf((const char *)value, "write %" SCNu64, &n) != 1 ||
            n % FILES != f || n < want || (fill(buf, n), memcmp(buf, value, SIZE))) {
            printf("FAIL %s: holds write %" PRIu64 " (%zu bytes), want a whole "
                   "write >= %" PRIu64 "\n", path, n, len, want);
            return 1;
        }
        if (n > newest)
            newest = n;
    }
    printf("power-loss check passed: %" PRIu64 " writes reported, newest on "
           "disk %" PRIu64 ", %u files never written\n", last, newest, missing);
    return 0;
}
