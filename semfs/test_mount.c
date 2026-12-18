#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700 // glibc < 2.12 shows pread/mkstemp only with XSI
#include "fallback.h"

#undef NDEBUG // checks have side effects: never compile them out
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void fresh_file(char *path)
{
    strcpy(path, "/tmp/semfs-mount-XXXXXX");
    int fd = mkstemp(path);
    assert(fd >= 0);
    assert(close(fd) == 0);
    assert(unlink(path) == 0);
}

static void append_path(SfWal *wal, const char *path, const char *value,
                        uint64_t expected)
{
    uint8_t key[SF_WAL_KEY_MAX];
    size_t path_len = strlen(path);
    key[0] = 'p';
    memcpy(key + 1, path, path_len);
    uint64_t seq = 0;
    assert(sf_wal_append(wal, SF_WAL_PUT, key, path_len + 1, value,
                         strlen(value), &seq));
    assert(seq == expected);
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
    SfWal wal;
    static SfIndex index;
    SfMount mount;
    assert(sf_wal_open(&wal, path, true, true));
    append_path(&wal, "/docs/readme", "hello", 1);
    append_path(&wal, "/docs/guide", "guide", 2);
    append_path(&wal, "/projects/a", "A", 3);
    assert(sf_index_load(&index, &wal));
    sf_mount_init(&mount, &wal, &index);

    bool is_dir = false;
    uint64_t size = 0;
    assert(sf_mount_info(&mount, "/", &is_dir, &size) && is_dir && size == 0);
    assert(sf_mount_info(&mount, "/docs", &is_dir, &size) &&
           is_dir && size == 0);
    assert(sf_mount_info(&mount, "/docs/readme", &is_dir, &size) &&
           !is_dir && size == 5);
    assert(!sf_mount_info(&mount, "/missing", &is_dir, &size));

    uint8_t buffer[16];
    size_t read_len = 0;
    assert(sf_mount_read(&mount, "/docs/readme", 0, buffer, 3, &read_len) &&
           read_len == 3 && !memcmp(buffer, "hel", 3));
    assert(sf_mount_read(&mount, "/docs/readme", 3, buffer, 16, &read_len) &&
           read_len == 2 && !memcmp(buffer, "lo", 2));
    assert(sf_mount_read(&mount, "/docs/readme", 99, buffer, 16, &read_len) &&
           read_len == 0);
    assert(!sf_mount_read(&mount, "/docs", 0, buffer, 16, &read_len));

    SfIndexEntry entries[8];
    size_t count = 0;
    assert(sf_mount_list(&mount, "/", entries, 8, &count) && count == 2);
    assert(name_is(&entries[0], "docs") && name_is(&entries[1], "projects"));
    assert(sf_mount_list(&mount, "/docs", entries, 8, &count) && count == 2);
    assert(name_is(&entries[0], "guide") && name_is(&entries[1], "readme"));

    const uint8_t *value = NULL;
    size_t value_len = 0;
    assert(sf_mount_lookup(&mount, "/docs/readme", &value, &value_len));
    assert(value_len == 5 && !memcmp(value, "hello", 5));
    uint64_t seq = 0;
    assert(sf_mount_write(&mount, "/docs/readme", 0, "updated", 7, &seq) &&
           seq == 5); // seq 4 is the IDENT before the first local write
    assert(sf_mount_read(&mount, "/docs/readme", 0, buffer, 16, &read_len) &&
           read_len == 7 && !memcmp(buffer, "updated", 7));
    assert(!sf_mount_write(&mount, "/docs", 0, "x", 1, &seq));
    assert(!sf_mount_write(&mount, "/missing", 0, "x", 1, &seq));

    // Truncate: grow zero-fills, shrink cuts; directories and missing paths
    // are refused and log nothing.
    uint64_t tip = wal.next_seq;
    assert(!sf_mount_truncate(&mount, "/docs", 0));
    assert(!sf_mount_truncate(&mount, "/missing", 0));
    assert(!sf_mount_truncate(&mount, "/docs/readme", SF_WAL_VALUE_MAX + 1));
    assert(wal.next_seq == tip);
    assert(sf_mount_truncate(&mount, "/docs/readme", 9));
    assert(sf_mount_read(&mount, "/docs/readme", 0, buffer, 16, &read_len) &&
           read_len == 9 && !memcmp(buffer, "updated\0\0", 9));
    assert(sf_mount_truncate(&mount, "/docs/readme", 2));
    assert(sf_mount_info(&mount, "/docs/readme", &is_dir, &size) &&
           !is_dir && size == 2);
    // A zero-length read needs no buffer.
    assert(sf_mount_read(&mount, "/docs/readme", 0, NULL, 0, &read_len) &&
           read_len == 0);
    // Missing arguments, or a mount with no WAL/index, fail cleanly.
    SfMount empty;
    sf_mount_init(&empty, NULL, NULL);
    sf_mount_init(NULL, &wal, &index);
    assert(!sf_mount_info(&empty, "/", &is_dir, &size));
    assert(!sf_mount_info(&mount, NULL, &is_dir, &size));
    assert(!sf_mount_info(&mount, "/", NULL, &size));
    assert(!sf_mount_read(&empty, "/docs/readme", 0, buffer, 16, &read_len));
    assert(!sf_mount_read(&mount, "/docs/readme", 0, NULL, 16, &read_len));
    assert(!sf_mount_read(&mount, "/docs/readme", 0, buffer, 16, NULL));
    assert(!sf_mount_write(&empty, "/docs/readme", 0, "x", 1, NULL));
    assert(!sf_mount_write(&mount, NULL, 0, "x", 1, NULL));
    assert(!sf_mount_truncate(&empty, "/docs/readme", 0));
    assert(!sf_mount_truncate(NULL, "/docs/readme", 0));
    assert(!sf_mount_lookup(NULL, "/docs/readme", &value, &value_len));
    assert(!sf_mount_list(NULL, "/", entries, 8, &count));
    assert(wal.next_seq == tip + 2);
    assert(sf_wal_close(&wal));

    assert(sf_wal_open(&wal, path, false, false));
    assert(sf_index_load(&index, &wal));
    sf_mount_init(&mount, &wal, &index);
    assert(sf_mount_read(&mount, "/docs/readme", 0, buffer, 16, &read_len) &&
           read_len == 2 && !memcmp(buffer, "up", 2));
    assert(sf_wal_close(&wal));
    assert(unlink(path) == 0);
    puts("mount tests passed");
    return 0;
}
