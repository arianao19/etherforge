// Version commit headers and page ids: a decoded version re-encodes to the
// input, its payload and kill paths stay inside, and ids round-trip.

#include "../index.c"
#include "fuzz.h"

#include <string.h>

static void put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (!size || size > SF_WAL_VALUE_MAX)
        return 0;
    SfVersion ver;
    if (!decode_version(data, size, &ver))
        return 0;
    CHECK(ver.depth <= SF_DEPTH_MAX);
    CHECK(ver.kill_count <= SF_RENAME_KILLS_MAX);
    CHECK(ver.payload >= data && ver.payload <= data + size &&
          ver.payload_len <= size &&
          (size_t)(ver.payload - data) <= size - ver.payload_len);
    size_t hdr = (size_t)(ver.payload - data);
    if (ver.depth == 0) {
        CHECK(ver.size <= SF_INLINE_MAX && ver.payload_len == ver.size);
    } else {
        CHECK(ver.payload_len % 12 == 0);
        uint64_t ids = ver.payload_len / 12;
        CHECK(ids > 0 && ids <= SF_PAGE_IDS);
    }
    static uint8_t again[SF_WAL_VALUE_MAX];
    put_be64(again, ver.size);
    put_be64(again + 8, ver.mtime);
    unsigned flags = (ver.has_base ? SF_VERSION_FLAG_BASE : 0) |
                     (ver.has_legacy_kill ? SF_VERSION_FLAG_LEGACY : 0) |
                     (ver.kill_count ? SF_VERSION_FLAG_RENAME : 0) |
                     (ver.is_new ? SF_VERSION_FLAG_NEW : 0) |
                     (ver.has_generation ? SF_VERSION_FLAG_GENERATION : 0);
    again[16] = (uint8_t)flags;
    again[17] = ver.depth;
    size_t at = SF_VERSION_HEAD;
    if (ver.has_base) {
        CHECK(at + SF_VERSION_BASE <= hdr);
        put_be32(again + at, ver.base.origin);
        put_be64(again + at + 4, ver.base.oseq);
        put_be64(again + at + 12, ver.base.lamport);
        at += SF_VERSION_BASE;
    }
    if (ver.has_legacy_kill) {
        CHECK(at + SF_VERSION_LEGACY <= hdr);
        put_be32(again + at, ver.legacy_kill.origin);
        put_be64(again + at + 4, ver.legacy_kill.oseq);
        put_be64(again + at + 12, ver.legacy_kill.lamport);
        at += SF_VERSION_LEGACY;
    }
    if (ver.has_generation) {
        CHECK(at + SF_VERSION_GENERATION <= hdr);
        put_be32(again + at, ver.generation.origin);
        put_be64(again + at + 4, ver.generation.oseq);
        put_be64(again + at + 12, ver.generation.lamport);
        at += SF_VERSION_GENERATION;
    }
    if (ver.kill_count) {
        CHECK(at + 1 <= hdr);
        again[at++] = ver.kill_count;
        for (unsigned i = 0; i < ver.kill_count; i++) {
            const SfVersionKill *k = &ver.kills[i];
            CHECK((k->kind == 'p' || k->kind == 'd') && k->path_len > 0 &&
                  k->path >= data && k->path_len <= size &&
                  (size_t)(k->path - data) <= size - k->path_len);
            CHECK(at + SF_RENAME_KILL_FIXED + k->path_len <= hdr);
            again[at++] = k->kind;
            put16(again + at, (uint16_t)k->path_len);
            at += 2;
            memcpy(again + at, k->path, k->path_len);
            at += k->path_len;
            put_be32(again + at, k->base.origin);
            put_be64(again + at + 4, k->base.oseq);
            put_be64(again + at + 12, k->base.lamport);
            at += SF_VERSION_BASE;
        }
    }
    CHECK(at == hdr);
    if (ver.payload_len)
        memcpy(again + at, ver.payload, ver.payload_len);
    CHECK(at + ver.payload_len == size);
    CHECK(!memcmp(again, data, size));
    if (ver.depth > 0)
        for (size_t i = 0; i < ver.payload_len; i += 12) {
            SfId id = id_decode(ver.payload + i);
            uint8_t raw[12];
            id_encode(raw, id);
            CHECK(!memcmp(raw, ver.payload + i, 12));
            CHECK(id_hole(id) == (id.origin == 0 && id.oseq == 0));
        }
    return 0;
}
