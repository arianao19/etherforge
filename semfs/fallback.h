#ifndef SEMFS_FALLBACK_H
#define SEMFS_FALLBACK_H

#include "index.h"
#include "wal.h"

typedef struct {
    SfWal *wal;
    SfIndex *index;
} SfMount;

void sf_mount_init(SfMount *mount, SfWal *wal, SfIndex *index);
bool sf_mount_lookup(const SfMount *mount, const char *path,
                     const uint8_t **value, size_t *value_len);
bool sf_mount_info(const SfMount *mount, const char *path, bool *is_dir,
                   uint64_t *size);
bool sf_mount_read(const SfMount *mount, const char *path, uint64_t offset,
                   void *buf, size_t capacity, size_t *read_len);
bool sf_mount_list(const SfMount *mount, const char *dir,
                   SfIndexEntry *entries, size_t capacity, size_t *count);
bool sf_mount_write(SfMount *mount, const char *path, uint64_t offset,
                    const void *data, size_t len, uint64_t *seq_out);
bool sf_mount_truncate(SfMount *mount, const char *path, uint64_t size);

#endif
