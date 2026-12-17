#ifndef WIREBUS_FRAME_H
#define WIREBUS_FRAME_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { WB_HEADER = 12, WB_MAX = 1472, WB_DATA = 1, WB_PING = 2, WB_PONG = 3 };

typedef struct {
    uint8_t type;
    uint32_t seq, ack;
    const uint8_t *payload;
    size_t size;
} Frame;

static inline void wb_put32(uint8_t *p, uint32_t n)
{
    p[0] = (uint8_t)(n >> 24);
    p[1] = (uint8_t)(n >> 16);
    p[2] = (uint8_t)(n >> 8);
    p[3] = (uint8_t)n;
}

static inline uint32_t wb_get32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 |
           (uint32_t)p[2] << 8 | p[3];
}

static inline bool wb_valid(size_t len, uint8_t type, uint32_t seq, uint32_t ack)
{
    if (len < WB_HEADER || len > WB_MAX || !seq)
        return false;
    if (type == WB_DATA)
        return true;
    return len == WB_HEADER && ((type == WB_PING && !ack) ||
                                (type == WB_PONG && ack));
}

// len covers the whole datagram. The caller owns all bytes after the header.
static inline bool wb_encode(uint8_t *p, size_t len, uint8_t type,
                             uint32_t seq, uint32_t ack)
{
    if (!p || !wb_valid(len, type, seq, ack))
        return false;
    p[0] = 'W';
    p[1] = 'B';
    p[2] = 1;
    p[3] = type;
    wb_put32(p + 4, seq);
    wb_put32(p + 8, ack);
    return true;
}

static inline bool wb_decode(const uint8_t *p, size_t len, Frame *out)
{
    if (!p || !out || len < WB_HEADER || p[0] != 'W' || p[1] != 'B' || p[2] != 1)
        return false;
    uint32_t seq = wb_get32(p + 4), ack = wb_get32(p + 8);
    if (!wb_valid(len, p[3], seq, ack))
        return false;
    *out = (Frame){p[3], seq, ack, p + WB_HEADER, len - WB_HEADER};
    return true;
}

#endif
