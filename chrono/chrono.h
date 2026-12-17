#ifndef CHRONO_H
#define CHRONO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum ChronoKind {
    CHRONO_KIND_NONE = 0,
    CHRONO_START = 1,
    CHRONO_STOP = 2,
    CHRONO_MARK = 3,
    CHRONO_SYSCALL = 4,
    CHRONO_SIGNAL = 5,
    CHRONO_EXIT = 6,
    CHRONO_SAMPLE = 7,
    CHRONO_RESOURCE = 8
};

typedef struct {
    uint64_t seq;
    uint64_t ts_ns;
    uint64_t arg0;
    uint64_t arg1;
    uint64_t code;
    uint32_t pid;
    uint16_t kind;
    uint16_t flags;
} ChronoEvent;

typedef struct {
    ChronoEvent *events;
    size_t capacity;
    size_t head;
    size_t count;
    uint64_t next_seq;
    uint64_t dropped;
} ChronoRing;

bool chrono_ring_init(ChronoRing *ring, ChronoEvent *storage, size_t capacity);
bool chrono_record(ChronoRing *ring, uint64_t ts_ns, uint16_t kind,
                   uint32_t pid, uint64_t code, uint64_t arg0, uint64_t arg1);
size_t chrono_ring_count(const ChronoRing *ring);
const ChronoEvent *chrono_ring_at(const ChronoRing *ring, size_t index);
const char *chrono_kind_name(uint16_t kind);
bool chrono_format_event(const ChronoEvent *event, char *buffer,
                         size_t capacity);
uint64_t chrono_now_ns(void);

#endif
