#include "fallback.h"

#include <string.h>

void sf_mount_init(SfMount *mount, SfWal *wal, SfIndex *index)
{
    if (mount) {
        mount->wal = wal;
        mount->index = index;
    }
}

bool sf_mount_lookup(const SfMount *mount, const char *path,
                     const uint8_t **value, size_t *value_len)
{
    return mount && sf_index_lookup(mount->index, path, value, value_len);
}

bool sf_mount_info(const SfMount *mount, const char *path, bool *is_dir,
                   uint64_t *size)
{
    if (!mount || !mount->index || !path || !is_dir || !size)
        return false;
    bool directory = false;
    if (!sf_index_exists(mount->index, path, &directory))
        return false;
    uint64_t length = 0;
    if (!directory) {
        const uint8_t *value = NULL;
        size_t value_len = 0;
        if (!sf_index_lookup(mount->index, path, &value, &value_len))
            return false;
        length = value_len;
    }
    *is_dir = directory;
    *size = length;
    return true;
}

bool sf_mount_read(const SfMount *mount, const char *path, uint64_t offset,
                   void *buf, size_t capacity, size_t *read_len)
{
    if (!mount || !mount->index || !path || !read_len || (capacity && !buf))
        return false;
    const uint8_t *value = NULL;
    size_t value_len = 0;
    // Files only: directories have no 'p' key, so lookup fails for them.
    if (!sf_index_lookup(mount->index, path, &value, &value_len))
        return false;
    if (offset >= value_len) {
        *read_len = 0;
        return true;
    }
    size_t available = value_len - (size_t)offset;
    size_t count = capacity < available ? capacity : available;
    if (count)
        memcpy(buf, value + (size_t)offset, count);
    *read_len = count;
    return true;
}

bool sf_mount_list(const SfMount *mount, const char *dir,
                   SfIndexEntry *entries, size_t capacity, size_t *count)
{
    return mount &&
           sf_index_list(mount->index, dir, entries, capacity, count);
}

bool sf_mount_write(SfMount *mount, const char *path, uint64_t offset,
                    const void *data, size_t len, uint64_t *seq_out)
{
    if (!mount || !mount->wal || !mount->index || !path)
        return false;
    bool is_dir = false;
    if (!sf_index_exists(mount->index, path, &is_dir) || is_dir)
        return false;
    return sf_index_write(mount->index, mount->wal, path, offset, data, len,
                          seq_out);
}

bool sf_mount_truncate(SfMount *mount, const char *path, uint64_t size)
{
    bool is_dir = false;
    return mount && mount->wal && mount->index && path &&
           sf_index_exists(mount->index, path, &is_dir) && !is_dir &&
           sf_index_truncate(mount->index, mount->wal, path, size, NULL);
}
