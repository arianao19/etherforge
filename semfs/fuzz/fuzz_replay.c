// Replay of arbitrary bytes as a WAL file: open never crashes, a loaded
// index has consistent slots and listing, and replaying twice agrees.

#include "../index.c"
#include "fuzz.h"

#include <string.h>
#ifdef _WIN32
#include "../os.h"
#else
#include <unistd.h>
#endif

static char fuzz_path[64];
static bool fuzz_ready;

static void cleanup(void)
{
    if (fuzz_ready)
        unlink(fuzz_path);
}

static uint64_t root_hash(SfIndex *index)
{
    size_t count = 0;
    CHECK(sf_index_list_scratch(index, "/", &count));
    uint64_t h = UINT64_C(1469598103934665603);
    for (size_t i = 0; i < count; i++) {
        const SfIndexEntry *e = &index->list[i];
        CHECK(e->name_len > 0);
        h = (h ^ e->type) * UINT64_C(1099511628211);
        for (size_t j = 0; j < e->name_len; j++)
            h = (h ^ e->name[j]) * UINT64_C(1099511628211);
    }
    return h;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (!fuzz_ready) {
        strcpy(fuzz_path, "/tmp/semfs-fuzz-replay-XXXXXX");
        int fd = mkstemp(fuzz_path);
        CHECK(fd >= 0 && close(fd) == 0);
        fuzz_ready = true;
        atexit(cleanup);
    }
    int fd = open(fuzz_path, O_WRONLY | O_TRUNC);
    CHECK(fd >= 0);
    size_t done = 0;
    while (done < size) {
        ssize_t n = write(fd, data + done, size - done);
        CHECK(n > 0);
        done += (size_t)n;
    }
    CHECK(close(fd) == 0);
    for (int repair = 0; repair < 2; repair++) {
        SfWal wal;
        if (!sf_wal_open(&wal, fuzz_path, false, repair != 0))
            continue;
        CHECK(wal.valid_end <= size && wal.next_seq >= 1);
        uint64_t hash = 0;
        for (int trial = 0; trial < 2; trial++) {
            SfIndex index;
            memset(&index, 0, sizeof index);
            sf_index_init(&index);
            if (!sf_index_load(&index, &wal)) {
                sf_index_free(&index);
                CHECK(trial == 0);
                break;
            }
            CHECK(index.key_used <= index.key_cap);
            CHECK(index.entry_count <= index.slot_cap);
            for (uint32_t i = 0; i < index.entry_count; i++) {
                const SfIndexSlot *slot = &index.slots[i];
                CHECK(slot->key_len > 0 && slot->key_off <= index.key_used &&
                      slot->key_len <= index.key_used - slot->key_off);
                CHECK(slot->head_count <= slot->head_cap);
                CHECK(slot->head_cap == 0 || slot->heads != NULL);
                uint8_t kind = index.keys[slot->key_off];
                CHECK(kind == 'p' || kind == 'd' || kind == 't' || kind == 'e');
            }
            uint64_t got = root_hash(&index);
            if (!trial)
                hash = got;
            else
                CHECK(got == hash);
            sf_index_free(&index);
        }
        CHECK(sf_wal_close(&wal));
    }
    return 0;
}
