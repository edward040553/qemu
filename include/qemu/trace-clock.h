/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef QEMU_TRACE_CLOCK_H
#define QEMU_TRACE_CLOCK_H

/* CPU time is optional. Never report wall time as thread CPU time. */
static inline int64_t trace_thread_cpu_ns(void)
{
#ifdef CLOCK_THREAD_CPUTIME_ID
    struct timespec ts;

    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) == 0) {
        return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
    }
#endif
    return 0;
}

static inline int64_t trace_monotonic_ns(void)
{
#ifdef CLOCK_MONOTONIC
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
    }
#endif
    return g_get_monotonic_time() * 1000;
}

static inline int64_t trace_monotonic_raw_ns(void)
{
#ifdef CLOCK_MONOTONIC_RAW
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC_RAW, &ts) == 0) {
        return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
    }
#endif
    return trace_monotonic_ns();
}

#endif
