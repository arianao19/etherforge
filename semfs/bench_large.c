// Large-file benchmark (section 9 of the proposal): sequential write, a
// 1-byte overwrite in a large file, 4 KiB appends with one session commit or
// one commit per append, rename by tree copy, and read latency. Prints wall
// time, log bytes and the log-bytes/data ratio. Build: make bench_large.
#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700
#define _DARWIN_C_SOURCE
#include "index.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "monotime.h"

static SfIndex index_state;
static SfWal wal;

static double seconds(void)
{
    return (double)wb_monotonic_ns() / 1e9;
}

static uint64_t wal_bytes(void)
{
    return wal.valid_end;
}

static void report(const char *name, double elapsed, uint64_t log_bytes,
                   uint64_t data_bytes)
{
    printf("%-34s %8.2f s  log %9llu B  ratio %.3f\n", name, elapsed,
           (unsigned long long)log_bytes,
           data_bytes ? (double)log_bytes / data_bytes : 0.0);
}

int main(int argc, char **argv)
{
    uint64_t big = UINT64_C(1) << 30;
    if (argc > 1)
        big = strtoull(argv[1], NULL, 10) * (UINT64_C(1024) * 1024);
    char dir[] = "/tmp/semfs-bench-large-XXXXXX", path[80];
    if (!mkdtemp(dir))
        return 1;
    snprintf(path, sizeof path, "%s/wal", dir);
    sf_index_init(&index_state);
    if (!sf_wal_open(&wal, path, true, true) ||
        !sf_index_load(&index_state, &wal))
        return 1;
    static uint8_t buf[SF_CHUNK_SIZE];
    for (size_t i = 0; i < sizeof buf; i++)
        buf[i] = (uint8_t)(i * 29 + 7);
    // 1 GiB sequential write, one session.
    uint64_t before = wal_bytes();
    double t = seconds();
    for (uint64_t at = 0; at < big; at += SF_CHUNK_SIZE) {
        size_t len = big - at < SF_CHUNK_SIZE ? (size_t)(big - at)
                                              : SF_CHUNK_SIZE;
        if (!sf_index_stage_write(&index_state, &wal, "/big", at, buf, len))
            return 2;
    }
    if (!sf_index_session_commit(&index_state, &wal, "/big"))
        return 2;
    report("sequential write 1 session", seconds() - t,
           wal_bytes() - before, big);
    // One-byte overwrite at the middle of the file.
    uint8_t one = 0x5a;
    before = wal_bytes();
    uint64_t syncs = wal.sync_count;
    t = seconds();
    if (!sf_index_stage_write(&index_state, &wal, "/big", big / 2, &one, 1) ||
        !sf_index_session_commit(&index_state, &wal, "/big"))
        return 2;
    report("1-byte overwrite", seconds() - t, wal_bytes() - before, 1);
    printf("  flushes %llu, sync fragments ~%llu\n",
           (unsigned long long)(wal.sync_count - syncs),
           (unsigned long long)((wal_bytes() - before) / 1000 + 1));
    // Random read latency (first 4 KiB of a chunk).
    uint32_t rng = 12345;
    uint8_t out[4096];
    uint64_t reads = 1000;
    t = seconds();
    for (uint64_t i = 0; i < reads; i++) {
        rng = rng * 1664525u + 1013904223u;
        uint64_t off = ((uint64_t)rng << 16) % (big - sizeof out);
        size_t got = 0;
        if (sf_index_read(&index_state, "/big", off, out, sizeof out, &got) !=
                SF_INDEX_READ_OK ||
            got != sizeof out)
            return 3;
    }
    double read_us = (seconds() - t) * 1e6 / reads;
    printf("%-34s %8.2f us/op (no page cache in the index)\n",
           "random 4 KiB read", read_us);
    // 4 KiB appends in one session.
    uint64_t appends = 16384; // 64 MiB
    before = wal_bytes();
    t = seconds();
    for (uint64_t i = 0; i < appends; i++)
        if (!sf_index_stage_write(&index_state, &wal, "/app", i * 4096, buf,
                                  4096))
            return 4;
    if (!sf_index_session_commit(&index_state, &wal, "/app"))
        return 4;
    report("4 KiB appends, 1 session", seconds() - t,
           wal_bytes() - before, appends * 4096);
    // Sixteen 4 KiB writes over one existing 64 KiB chunk in one session.
    if (!sf_index_stage_write(&index_state, &wal, "/sixteen", 0, buf,
                              SF_CHUNK_SIZE) ||
        !sf_index_session_commit(&index_state, &wal, "/sixteen"))
        return 4;
    before = wal_bytes();
    t = seconds();
    for (uint64_t i = 0; i < 16; i++)
        if (!sf_index_stage_write(&index_state, &wal, "/sixteen", i * 4096,
                                  buf, 4096))
            return 4;
    if (!sf_index_session_commit(&index_state, &wal, "/sixteen"))
        return 4;
    report("16 x 4 KiB writes, 1 chunk", seconds() - t,
           wal_bytes() - before, 16 * 4096);
    // 4 KiB appends, one commit (fsync) each (sample 256 = 1 MiB).
    uint64_t each = 256;
    before = wal_bytes();
    t = seconds();
    for (uint64_t i = 0; i < each; i++)
        if (!sf_index_write(&index_state, &wal, "/app2", i * 4096, buf, 4096,
                            NULL))
            return 5;
    report("4 KiB appends, commit each", seconds() - t,
           wal_bytes() - before, each * 4096);
    // Rename of a 4 GiB sparse file: only the tree ids move.
    uint8_t tail = 'z';
    if (!sf_index_stage_write(&index_state, &wal, "/four", UINT64_C(4) << 30,
                              &tail, 1) ||
        !sf_index_session_commit(&index_state, &wal, "/four"))
        return 6;
    before = wal_bytes();
    t = seconds();
    if (!sf_index_rename(&index_state, &wal, "/four", "/four2", NULL, NULL))
        return 6;
    report("rename of 4 GiB file", seconds() - t, wal_bytes() - before, 0);
    sf_wal_close(&wal);
    unlink(path);
    rmdir(dir);
    return 0;
}
