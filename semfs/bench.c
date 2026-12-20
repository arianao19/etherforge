// Reproducible micro-benchmark for the index + WAL hot paths.
//   ./bench [entries] [value_bytes]   (build: make bench; bigger arenas via
//   CPPFLAGS, e.g. -DSF_INDEX_MAX_ENTRIES=65536 -DSF_INDEX_VALUE_BYTES=67108864)
// Prints wall time per phase and per operation. Every write is fsynced, as
// in semfsd, so create/rewrite include the device's fsync latency.
#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700 // glibc < 2.12 shows pread/mkstemp only with XSI
#define _DARWIN_C_SOURCE // macOS hides POSIX.1-2008 mkdtemp under strict POSIX
#include "auth.h"
#include "index.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "monotime.h"

static SfIndex index_state;
static uint8_t value[SF_WAL_VALUE_MAX];
static uint8_t hashed[65536];
static double seconds(void);

static void crypto_bench(const char *dir)
{
    for (size_t i = 0; i < sizeof hashed; i++)
        hashed[i] = (uint8_t)(i * 29u + 11u);
    uint8_t digest[32];
    double best_hash = 0, best_crc = 0;
    for (int round = 0; round < 3; round++) {
        double t = seconds();
        sf_sha256(hashed, sizeof hashed, digest);
        double took = seconds() - t;
        if (round == 0 || took < best_hash)
            best_hash = took;
        t = seconds();
        volatile uint32_t crc = sf_wal_crc32(hashed, sizeof hashed);
        (void)crc;
        took = seconds() - t;
        if (round == 0 || took < best_crc)
            best_crc = took;
    }
    printf("%-22s %9.2f MB/s (64 KiB)\n", "SHA-256",
           sizeof hashed / best_hash / 1e6);
    printf("%-22s %9.2f MB/s (64 KiB)\n", "CRC-32",
           sizeof hashed / best_crc / 1e6);
    char path[96];
    snprintf(path, sizeof path, "%s/io", dir);
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0)
        return;
    // 64 KiB append + durable flush, 100 rounds.
    double flush_total = 0;
    const int rounds = 100;
    for (int i = 0; i < rounds; i++) {
        double t = seconds();
        ssize_t wrote = write(fd, hashed, sizeof hashed);
        if (wrote != (ssize_t)sizeof hashed || !sf_wal_durable(fd)) {
            close(fd);
            unlink(path);
            return;
        }
        flush_total += seconds() - t;
    }
    printf("%-22s %9.3f ms (64 KiB + flush)\n", "append+flush",
           flush_total * 1000 / rounds);
    if (ftruncate(fd, 0) < 0 || lseek(fd, 0, SEEK_SET) < 0) {
        close(fd);
        unlink(path);
        return;
    }
    // 512 MiB of 64 KiB appends, then one durable flush.
    const uint64_t stream = UINT64_C(512) * 1024 * 1024;
    double t = seconds();
    for (uint64_t done = 0; done < stream; done += sizeof hashed) {
        if (write(fd, hashed, sizeof hashed) != (ssize_t)sizeof hashed)
            break;
    }
    double stream_took = seconds() - t;
    bool flushed = sf_wal_durable(fd);
    stream_took = seconds() - t;
    if (flushed)
        printf("%-22s %9.2f MB/s (512 MiB, one flush)\n", "stream",
               stream / stream_took / 1e6);
    close(fd);
    unlink(path);
}

static double seconds(void)
{
    return (double)wb_monotonic_ns() / 1e9;
}

static void report(const char *phase, double elapsed, unsigned ops)
{
    printf("%-22s %9.3f s %10.2f us/op\n", phase, elapsed,
           ops ? elapsed * 1e6 / ops : 0.0);
}

int main(int argc, char **argv)
{
    unsigned n = argc > 1 ? (unsigned)strtoul(argv[1], NULL, 10) : 4000;
    size_t size = argc > 2 ? (size_t)strtoul(argv[2], NULL, 10) : 256;
    if (!n || !size || n >= SF_INDEX_MAX_ENTRIES || size > SF_WAL_VALUE_MAX ||
        (uint64_t)n * size > SF_INDEX_VALUE_BYTES) {
        fprintf(stderr, "bench: %u x %zu: need 1+ files of 1+ bytes that fit "
                        "the index arenas\n", n, size);
        return 2;
    }
    // Private directory: nobody else can plant a file or link at the path.
    char dir[] = "/tmp/semfs-bench-XXXXXX", path[64];
    if (!mkdtemp(dir))
        return 1;
    snprintf(path, sizeof path, "%s/bench.wal", dir);
    SfWal wal;
    if (!sf_wal_open(&wal, path, true, true)) {
        rmdir(dir);
        return 1;
    }
    crypto_bench(dir);
    sf_index_init(&index_state);
    for (size_t i = 0; i < size; i++)
        value[i] = (uint8_t)(i * 31u + 7u);
    char name[32];

    double t = seconds();
    for (unsigned i = 0; i < n; i++) {
        snprintf(name, sizeof name, "/bench/f%u", i);
        if (!sf_index_write(&index_state, &wal, name, 0, value, size, NULL))
            return 3;
    }
    report("create (fsync each)", seconds() - t, n);

    t = seconds();
    for (unsigned i = 0; i < n; i++) {
        snprintf(name, sizeof name, "/bench/f%u", i);
        if (!sf_index_write(&index_state, &wal, name, 0, value,
                            size - (i % 2), NULL))
            return 3;
    }
    report("rewrite (fsync each)", seconds() - t, n);

    const uint8_t *found = NULL;
    size_t found_len = 0;
    unsigned hits = 0, rounds = 20;
    t = seconds();
    for (unsigned r = 0; r < rounds; r++)
        for (unsigned i = 0; i < n; i++) {
            snprintf(name, sizeof name, "/bench/f%u", (i * 7919u) % n);
            hits += sf_index_lookup(&index_state, name, &found, &found_len);
        }
    report("lookup (random)", seconds() - t, n * rounds);
    if (hits != n * rounds)
        return 4;

    t = seconds();
    hits = 0;
    for (unsigned r = 0; r < rounds; r++)
        for (unsigned i = 0; i < n; i++) {
            snprintf(name, sizeof name, "/bench/f%u", (i * 7919u) % n);
            bool is_dir = false;
            hits += sf_index_exists(&index_state, name, &is_dir) &&
                    sf_index_lookup(&index_state, name, &found, &found_len);
        }
    report("getattr", seconds() - t, n * rounds);
    if (hits != n * rounds)
        return 4;

    SfIndexEntry *entries = malloc((size_t)n * sizeof *entries);
    if (!entries)
        return 4;
    t = seconds();
    for (unsigned r = 0; r < rounds; r++) {
        size_t listed = 0;
        if (!sf_index_list(&index_state, "/bench", entries, n, &listed) ||
            listed != n)
            return 4;
    }
    report("readdir", seconds() - t, n * rounds);
    free(entries);

    uint64_t records = wal.next_seq - 1;
    t = seconds();
    if (!sf_index_load(&index_state, &wal))
        return 5;
    double load = seconds() - t;
    report("load (replay WAL)", load, (unsigned)records);
    printf("%-22s %9.1f MB/s (%llu records, %llu bytes)\n", "replay throughput",
           (double)wal.valid_end / load / 1e6, (unsigned long long)records,
           (unsigned long long)wal.valid_end);
    sf_wal_close(&wal);
    unlink(path);
    rmdir(dir);
    return 0;
}
