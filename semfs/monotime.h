#ifndef SF_MONOTIME_H
#define SF_MONOTIME_H

// Monotonic nanoseconds on every POSIX-ish system, old ones included:
// clock_gettime (POSIX.1-2001; glibc < 2.17 links it with LDLIBS=-lrt),
// mach_absolute_time on Darwin < 10.12 (no clock_gettime there), then the
// realtime clock (not monotonic across clock steps) where neither exists;
// QueryPerformanceCounter on Windows (mingw's clock_gettime needs winpthread).
// Returns 0 only if the clock itself fails. Test builds may #undef
// CLOCK_MONOTONIC before including this to force a fallback path.
#include <stdint.h>
#include <time.h>
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h> // before windows.h, which would pull in winsock 1
#include <windows.h>
#elif !defined(CLOCK_MONOTONIC) && defined(__APPLE__)
#include <mach/mach_time.h>
#elif !defined(CLOCK_MONOTONIC) && !defined(CLOCK_REALTIME)
#include <sys/time.h> // pre-2001 systems: gettimeofday is all there is
#endif

static inline uint64_t sf_monotonic_ns(void)
{
#if defined(_WIN32)
    static LARGE_INTEGER rate;
    LARGE_INTEGER now;
    if ((!rate.QuadPart && !QueryPerformanceFrequency(&rate)) ||
        !QueryPerformanceCounter(&now))
        return 0;
    uint64_t ticks = (uint64_t)now.QuadPart, hz = (uint64_t)rate.QuadPart;
    return ticks / hz * UINT64_C(1000000000) +
           ticks % hz * UINT64_C(1000000000) / hz;
#elif defined(CLOCK_MONOTONIC)
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t) < 0)
        return 0;
    return (uint64_t)t.tv_sec * UINT64_C(1000000000) + (uint64_t)t.tv_nsec;
#elif defined(__APPLE__)
    static mach_timebase_info_data_t base;
    if (!base.denom && mach_timebase_info(&base) != 0)
        return 0;
    uint64_t ticks = mach_absolute_time();
    // Split so ticks * numer cannot overflow (PowerPC timebase is not 1/1).
    return ticks / base.denom * base.numer +
           ticks % base.denom * base.numer / base.denom;
#elif defined(CLOCK_REALTIME)
    struct timespec t;
    if (clock_gettime(CLOCK_REALTIME, &t) < 0)
        return 0;
    return (uint64_t)t.tv_sec * UINT64_C(1000000000) + (uint64_t)t.tv_nsec;
#else
    struct timeval t;
    if (gettimeofday(&t, NULL) < 0)
        return 0;
    return (uint64_t)t.tv_sec * UINT64_C(1000000000) +
           (uint64_t)t.tv_usec * 1000u;
#endif
}

#endif
