#define _POSIX_C_SOURCE 200809L
#include "chrono.h"

#undef NDEBUG // checks have side effects: never compile them out
#include <assert.h>
#include <stdio.h>
#include <string.h>

int main(void)
{
    assert(sizeof(ChronoEvent) == 48);
    assert(!strcmp(chrono_kind_name(CHRONO_RESOURCE), "RESOURCE"));
    ChronoEvent storage[4];
    ChronoRing ring;
    assert(!chrono_ring_init(NULL, storage, 4));
    assert(!chrono_ring_init(&ring, NULL, 4));
    assert(!chrono_ring_init(&ring, storage, 0));
    assert(chrono_ring_init(&ring, storage, 4));
    assert(chrono_ring_count(&ring) == 0);
    assert(chrono_ring_at(&ring, 0) == NULL);
    assert(!chrono_record(&ring, 0, CHRONO_KIND_NONE, 1, 0, 0, 0));
    assert(!chrono_record(NULL, 0, CHRONO_MARK, 1, 0, 0, 0));

    assert(chrono_record(&ring, 100, CHRONO_START, 10, 0, 0, 0));
    assert(chrono_record(&ring, 200, CHRONO_MARK, 10, 7, 11, 22));
    assert(chrono_record(&ring, 300, CHRONO_SYSCALL, 10, 4, 5, 6));
    assert(chrono_record(&ring, 400, CHRONO_EXIT, 10, 0, 300, 0));
    assert(chrono_ring_count(&ring) == 4 && ring.dropped == 0);
    assert(chrono_ring_at(&ring, 0)->seq == 1);
    assert(chrono_ring_at(&ring, 3)->seq == 4);
    assert(chrono_ring_at(&ring, 4) == NULL);

    assert(chrono_record(&ring, 500, CHRONO_MARK, 10, 8, 0, 0));
    assert(chrono_record(&ring, 600, CHRONO_STOP, 10, 9, 0, 0));
    assert(chrono_ring_count(&ring) == 4 && ring.dropped == 2);
    assert(chrono_ring_at(&ring, 0)->seq == 3);
    assert(chrono_ring_at(&ring, 0)->ts_ns == 300);
    assert(chrono_ring_at(&ring, 3)->seq == 6);
    assert(chrono_ring_at(&ring, 3)->kind == CHRONO_STOP);

    char line[128];
    const ChronoEvent *mark = chrono_ring_at(&ring, 2);
    assert(mark && mark->seq == 5 && mark->kind == CHRONO_MARK);
    assert(chrono_format_event(mark, line, sizeof line));
    assert(!strcmp(line,
                   "seq=5 ts_ns=500 kind=MARK pid=10 code=8 arg0=0 arg1=0"));
    assert(!chrono_format_event(mark, line, 8));
    assert(!chrono_format_event(NULL, line, sizeof line));

    // Every kind name round-trips through --filter; anything else is UNKNOWN.
    const char *names[] = {"UNKNOWN", "START", "STOP", "MARK", "SYSCALL",
                           "SIGNAL", "EXIT", "SAMPLE", "RESOURCE", "UNKNOWN"};
    for (uint16_t kind = 0; kind <= CHRONO_RESOURCE + 1; kind++)
        assert(!strcmp(chrono_kind_name(kind), names[kind]));
    assert(!strcmp(chrono_kind_name(UINT16_MAX), "UNKNOWN"));
    assert(chrono_ring_count(NULL) == 0 && chrono_ring_at(NULL, 0) == NULL);

    // Widest line (all fields at maximum) fits the CLI's 160-byte buffer.
    ChronoEvent wide;
    memset(&wide, 0xff, sizeof wide);
    wide.kind = CHRONO_RESOURCE;
    char big[160];
    assert(chrono_format_event(&wide, big, sizeof big));
    assert(chrono_format_event(&wide, big, strlen(big) + 1));
    assert(!chrono_format_event(&wide, big, strlen(big)));

    // A one-slot ring under a long run: only the newest survives, seq has no
    // gaps and every overwrite is counted.
    ChronoEvent one;
    assert(chrono_ring_init(&ring, &one, 1));
    for (uint64_t i = 1; i <= 100000; i++)
        assert(chrono_record(&ring, i, CHRONO_SAMPLE, 1, i, 0, 0));
    assert(chrono_ring_count(&ring) == 1 && ring.dropped == 99999);
    assert(chrono_ring_at(&ring, 0)->seq == 100000);
    assert(chrono_ring_at(&ring, 0)->code == 100000);

    // Every field is stored, and the reserved flags start at zero.
    ChronoEvent three[3];
    memset(three, 0xff, sizeof three);
    assert(chrono_ring_init(&ring, three, 3));
    assert(chrono_record(&ring, 1, CHRONO_MARK, 2, 3, 4, 5));
    const ChronoEvent *got = chrono_ring_at(&ring, 0);
    assert(got->ts_ns == 1 && got->pid == 2 && got->code == 3 &&
           got->arg0 == 4 && got->arg1 == 5 && got->flags == 0);
    // A capacity that is not a power of two: the oldest index wraps right.
    for (uint64_t i = 2; i <= 5; i++)
        assert(chrono_record(&ring, i, CHRONO_MARK, 2, i, 0, 0));
    assert(chrono_ring_at(&ring, 0)->seq == 3 &&
           chrono_ring_at(&ring, 2)->seq == 5);
    // A ring missing storage or capacity alone is refused, never written.
    ChronoRing broken = ring;
    broken.events = NULL;
    assert(!chrono_record(&broken, 1, CHRONO_MARK, 1, 0, 0, 0));
    broken = ring;
    broken.capacity = 0;
    assert(!chrono_record(&broken, 1, CHRONO_MARK, 1, 0, 0, 0));
    assert(!chrono_format_event(got, NULL, sizeof line));

    uint64_t first = chrono_now_ns();
    uint64_t second = chrono_now_ns();
    assert(first > 0 && second >= first);
    puts("chrono tests passed");
    return 0;
}
