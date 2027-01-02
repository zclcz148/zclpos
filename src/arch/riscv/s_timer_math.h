#ifndef ZCLPOS_ARCH_RISCV_S_TIMER_MATH_H
#define ZCLPOS_ARCH_RISCV_S_TIMER_MATH_H

#include <stdbool.h>
#include <stddef.h>
#include "types.h"

/*
 * Advance a phase-locked absolute deadline by at least one interval.
 * If the handler is late, skip expired periods instead of programming an
 * already-expired deadline and taking an immediate interrupt storm.
 */
static inline bool
arch_s_timer_advance_deadline(u64  previous_deadline,
                              u64  now,
                              u64  interval,
                              u64* next_deadline,
                              u64* skipped_periods)
{
    if (next_deadline == NULL || skipped_periods == NULL || interval == 0U)
        return false;

    u64 periods = 1U;
    if (now >= previous_deadline) {
        const u64 elapsed         = now - previous_deadline;
        const u64 elapsed_periods = elapsed / interval;
        if (elapsed_periods == UINT64_MAX)
            return false;
        periods = elapsed_periods + 1U;
    }

    const u64 available = UINT64_MAX - previous_deadline;
    if (periods > available / interval)
        return false;

    const u64 candidate = previous_deadline + periods * interval;
    /* UINT64_MAX is the SBI TIME disarm sentinel, not a usable deadline. */
    if (candidate == UINT64_MAX)
        return false;

    *next_deadline   = candidate;
    *skipped_periods = periods - 1U;
    return true;
}

/*
 * Compute software-observed delivery lateness and inter-arrival deviation.
 * Jitter here is the absolute deviation of delivered interrupt spacing from
 * one configured period; skipped periods are intentionally visible as a
 * large deviation and are also counted separately by the timer backend.
 */
static inline bool
arch_s_timer_measure_delivery(u64  deadline,
                              u64  previous_delivery,
                              u64  now,
                              u64  interval,
                              u64* lateness,
                              u64* jitter)
{
    if (interval == 0U || lateness == NULL || jitter == NULL)
        return false;

    *lateness         = now > deadline ? now - deadline : 0U;
    const u64 elapsed = now >= previous_delivery ? now - previous_delivery : 0U;
    *jitter           = elapsed >= interval ? elapsed - interval : interval - elapsed;
    return true;
}

#endif
