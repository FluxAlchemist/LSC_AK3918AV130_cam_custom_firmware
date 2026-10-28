#pragma once
/* Clock helpers that bypass libc's clock_gettime()/time().
 *
 * ak_rtsp is built against Zig's musl, which uses a 64-bit time_t on 32-bit
 * ARM and tries the time64 clock_gettime syscall (403) before the legacy one.
 * On this vendor 4.4 kernel that path was observed on hardware (by armSeb,
 * issue #2) to return erratic CLOCK_MONOTONIC values — jumping forward tens
 * of seconds and going backwards between 1 s polls — which broke night.c's
 * anti-flap lock so the automatic night->day switch never fired.
 *
 * These issue the legacy 32-bit clock_gettime syscall (__NR_clock_gettime =
 * 263 on ARM EABI, present on every kernel) directly with the matching
 * 32-bit timespec layout, and fall back to libc if it ever fails. */

#include <stdint.h>
#include <time.h>
#include <unistd.h>
#include <sys/syscall.h>

#define AK_NR_CLOCK_GETTIME32 263   /* ARM EABI __NR_clock_gettime (32-bit) */

struct ak_timespec32 { int32_t tv_sec; int32_t tv_nsec; };

static inline int ak_clock_get(clockid_t clk, uint32_t *sec, uint32_t *nsec)
{
#if defined(__arm__) && !defined(__aarch64__)
    struct ak_timespec32 t = { 0, 0 };
    if (syscall(AK_NR_CLOCK_GETTIME32, clk, &t) == 0) {
        *sec  = (uint32_t)t.tv_sec;
        *nsec = (uint32_t)t.tv_nsec;
        return 0;
    }
#endif
    struct timespec ts = { 0, 0 };
    if (clock_gettime(clk, &ts) != 0) return -1;
    *sec  = (uint32_t)ts.tv_sec;
    *nsec = (uint32_t)ts.tv_nsec;
    return 0;
}

/* Milliseconds on CLOCK_MONOTONIC (time since boot). */
static inline long long ak_mono_ms(void)
{
    uint32_t s = 0, ns = 0;
    ak_clock_get(CLOCK_MONOTONIC, &s, &ns);
    return (long long)s * 1000 + ns / 1000000;
}

/* Seconds on CLOCK_REALTIME (replacement for time(NULL)). */
static inline uint32_t ak_real_sec(void)
{
    uint32_t s = 0, ns = 0;
    ak_clock_get(CLOCK_REALTIME, &s, &ns);
    return s;
}
