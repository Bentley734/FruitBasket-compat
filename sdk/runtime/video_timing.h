#pragma once
#include <stdint.h>

#define FB_DIGAMMA_FRAME_SECONDS 0.040
#define FB_DIGAMMA_FALLBACK_SECONDS 0.48
#define FB_DIGAMMA_SMOOTH_SECONDS (1.0 / 60.0)
#define FB_DIGAMMA_NATIVE_MIN_SECONDS (1.0 / 72.0)
#define FB_DIGAMMA_RETRY_SECONDS (2.0 * FB_DIGAMMA_SMOOTH_SECONDS)
#define FB_DIGAMMA_POLL_US 4000
#define FB_DIGAMMA_MAX_CATCHUP 3

static inline int fb_wait_us(double left, int maximum) {
    double microseconds = left * 1000000.0;
    if (microseconds <= 0) return 0;
    if (microseconds >= maximum) return maximum;
    return (int)microseconds + 1;
}

// A short delay keeps its original phase. After a longer stall, cap catch-up
// and schedule the next frame normally instead of spending the next tick behind.
static inline unsigned fb_native_steps(double now, double *next, double interval, unsigned *resynced) {
    unsigned steps = 0;
    while (steps < FB_DIGAMMA_MAX_CATCHUP && now + 0.000001 >= *next) {
        *next += interval;
        steps++;
    }
    if (now >= *next) {
        *next = now + interval;
        (*resynced)++;
    }
    return steps;
}

// Advance one deadline without building up overdue work or drifting on each tick.
static inline int fb_frame_due(double now, double *next, double interval) {
    double remaining = *next - now;
    if (remaining > 0.000001 && remaining <= interval + 0.000001) return 0;
    *next = remaining >= -interval && remaining <= 0.000001 ? *next + interval : now + interval;
    return 1;
}

// Dynamic generations wrap from 255 to 1. Zero is the registration image.
static inline int fb_frame_newer(uint8_t incoming, uint8_t current) {
    if (!incoming) return 0;
    if (!current) return 1;
    unsigned delta = ((unsigned)incoming + 255u - current) % 255u;
    return delta && delta <= 127u;
}
