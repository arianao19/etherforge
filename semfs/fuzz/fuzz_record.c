// WAL record and header parsing: an accepted record re-encodes to the input,
// key and value stay inside it, and every v3 delete value length is allowed.

#include "../wal.c"
#include "fuzz.h"

#include <string.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (!size)
        return 0;
    unsigned op = 0;
    uint64_t seq = 0;
    const uint8_t *key = NULL, *value = NULL;
    size_t key_len = 0, value_len = 0;
    if (!sf_wal_parse_record(data, size, &op, &seq, &key, &key_len, &value,
                             &value_len))
        return 0;
    unsigned version = data[4];
    size_t hlen = version == 1 ? SF_WAL_HEADER : SF_WAL_HEADER_V2;
    CHECK(version >= 1 && version <= 3);
    CHECK(size >= hlen && size <= SF_WAL_RECORD_MAX);
    CHECK(seq > 0 && key_len <= SF_WAL_KEY_MAX &&
          value_len <= SF_WAL_VALUE_MAX);
    CHECK((size_t)(key - data) == hlen && key_len + value_len == size - hlen);
    if (value_len)
        CHECK(value >= data && value <= data + size &&
              (size_t)(value - data) <= size - value_len);
    if (version == 3 && op == SF_WAL_DELETE)
        CHECK(value_len == 0 || value_len == 20 || value_len == 40);
    static uint8_t again[SF_WAL_RECORD_MAX];
    memset(again, 0, hlen);
    memcpy(again, magic, sizeof magic);
    again[4] = (uint8_t)version;
    again[5] = (uint8_t)op;
    put16(again + 6, 0);
    put64(again + 8, seq);
    put32(again + 16, (uint32_t)key_len);
    put32(again + 20, (uint32_t)value_len);
    if (version != 1) {
        SfStamp stamp;
        sf_wal_record_stamp(data, &stamp);
        put32(again + 28, stamp.origin);
        put64(again + 32, stamp.oseq);
        put64(again + 40, stamp.lamport);
    }
    put32(again + 24,
          crc_record(again, hlen, key, key_len, value, value_len));
    if (key_len)
        memcpy(again + hlen, key, key_len);
    if (value_len)
        memcpy(again + hlen + key_len, value, value_len);
    CHECK(hlen + key_len + value_len == size);
    CHECK(!memcmp(again, data, size));
    return 0;
}
