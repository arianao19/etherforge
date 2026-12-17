#define _POSIX_C_SOURCE 200809L
#include "chrono.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "monotime.h"

bool chrono_ring_init(ChronoRing *ring, ChronoEvent *storage, size_t capacity)
{
    if (!ring || !storage || !capacity)
        return false;
    memset(ring, 0, sizeof *ring);
    ring->events = storage;
    ring->capacity = capacity;
    ring->next_seq = 1;
    return true;
}

bool chrono_record(ChronoRing *ring, uint64_t ts_ns, uint16_t kind,
                   uint32_t pid, uint64_t code, uint64_t arg0, uint64_t arg1)
{
    if (!ring || !ring->events || !ring->capacity || !kind)
        return false;
    ChronoEvent event;
    memset(&event, 0, sizeof event);
    event.seq = ring->next_seq;
    event.ts_ns = ts_ns;
    event.arg0 = arg0;
    event.arg1 = arg1;
    event.pid = pid;
    event.kind = kind;
    event.code = code;
    if (ring->count == ring->capacity)
        ring->dropped++;
    else
        ring->count++;
    ring->events[ring->head] = event;
    ring->head = (ring->head + 1) % ring->capacity;
    ring->next_seq++;
    return true;
}

size_t chrono_ring_count(const ChronoRing *ring)
{
    return ring ? ring->count : 0;
}

const ChronoEvent *chrono_ring_at(const ChronoRing *ring, size_t index)
{
    if (!ring || !ring->events || index >= ring->count)
        return NULL;
    size_t start = (ring->head + ring->capacity - ring->count) % ring->capacity;
    return &ring->events[(start + index) % ring->capacity];
}

const char *chrono_kind_name(uint16_t kind)
{
    switch (kind) {
    case CHRONO_START:
        return "START";
    case CHRONO_STOP:
        return "STOP";
    case CHRONO_MARK:
        return "MARK";
    case CHRONO_SYSCALL:
        return "SYSCALL";
    case CHRONO_SIGNAL:
        return "SIGNAL";
    case CHRONO_EXIT:
        return "EXIT";
    case CHRONO_SAMPLE:
        return "SAMPLE";
    case CHRONO_RESOURCE:
        return "RESOURCE";
    default:
        return "UNKNOWN";
    }
}

bool chrono_format_event(const ChronoEvent *event, char *buffer,
                         size_t capacity)
{
    if (!event || !buffer || !capacity)
        return false;
    int written = snprintf(
        buffer, capacity,
        "seq=%" PRIu64 " ts_ns=%" PRIu64 " kind=%s pid=%" PRIu32
        " code=%" PRIu64 " arg0=%" PRIu64 " arg1=%" PRIu64,
        event->seq, event->ts_ns, chrono_kind_name(event->kind), event->pid,
        event->code, event->arg0, event->arg1);
    return written >= 0 && (size_t)written < capacity;
}

uint64_t chrono_now_ns(void)
{
    return wb_monotonic_ns();
}
