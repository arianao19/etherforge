#define _POSIX_C_SOURCE 200809L
#include "frame.h"
#undef NDEBUG // checks have side effects: never compile them out
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include "os.h" // nanosleep
#endif
// Hide CLOCK_MONOTONIC so the fallback that old systems use (Darwin < 10.12:
// mach_absolute_time; elsewhere the realtime clock) runs on this one.
#undef CLOCK_MONOTONIC
#include "monotime.h"

static void test_fallback_clock(void)
{
    struct timespec pause = {0, 20000000};
    uint64_t start = wb_monotonic_ns();
    assert(start && !nanosleep(&pause, NULL));
    uint64_t elapsed = wb_monotonic_ns() - start;
    assert(elapsed >= 15000000u && elapsed < 2000000000u);
}

static void test_bytes(void)
{
    const uint8_t expected[] = {87, 66, 1, 1, 128, 2, 3, 4, 5, 6, 7, 255, 42};
    uint8_t buf[sizeof expected] = {0};
    buf[WB_HEADER] = 42;
    assert(wb_encode(buf, sizeof buf, WB_DATA, 0x80020304, 0x050607ff));
    assert(memcmp(buf, expected, sizeof buf) == 0);
    Frame f;
    assert(wb_decode(buf, sizeof buf, &f));
    assert(f.type == WB_DATA && f.seq == 0x80020304 && f.ack == 0x050607ff);
    assert(f.payload == buf + WB_HEADER && f.size == 1 && *f.payload == 42);
}

int main(void)
{
    uint8_t b[WB_MAX + 1];
    Frame f;
    test_bytes();
    assert(wb_encode(b, WB_MAX, WB_DATA, UINT32_MAX, 0));
    assert(wb_decode(b, WB_MAX, &f) && f.size == 1460);
    assert(!wb_decode(b, sizeof b, &f) && !wb_decode(b, 11, &f));
    assert(!wb_encode(b, 11, WB_DATA, 1, 0));
    assert(!wb_encode(b, 12, WB_DATA, 0, 0));
    assert(!wb_encode(b, 12, WB_PONG, 1, 0));
    assert(wb_encode(b, 12, WB_PING, 1, 0));
    assert(!wb_decode(b, 13, &f));
    b[3] = 99;
    assert(!wb_decode(b, 12, &f));
    b[3] = WB_DATA;
    b[2] = 2;
    assert(!wb_decode(b, 12, &f));
    test_fallback_clock();
    puts("frame tests passed");
}
