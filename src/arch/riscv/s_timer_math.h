#ifndef ZCLPOS_ARCH_RISCV_S_TIMER_MATH_H
#define ZCLPOS_ARCH_RISCV_S_TIMER_MATH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * Advance a phase-locked absolute deadline by at least one interval.
 * If the handler is late, skip expired periods instead of programming an
 * already-expired deadline and taking an immediate interrupt storm.
 */
static inline bool arch_s_timer_advance_deadline(uint64_t previous_deadline,
                                                 uint64_t now,
                                                 uint64_t interval,
                                                 uint64_t* next_deadline,
                                                 uint64_t* skipped_periods)
{
    if (next_deadline == NULL || skipped_periods == NULL || interval == 0U)
        return false;

    uint64_t periods = 1U;
    if (now >= previous_deadline) {
        const uint64_t elapsed = now - previous_deadline;
        const uint64_t elapsed_periods = elapsed / interval;
        if (elapsed_periods == UINT64_MAX)
            return false;
        periods = elapsed_periods + 1U;
    }

    const uint64_t available = UINT64_MAX - previous_deadline;
    if (periods > available / interval)
        return false;

    const uint64_t candidate = previous_deadline + periods * interval;
    /* UINT64_MAX is the SBI TIME disarm sentinel, not a usable deadline. */
    if (candidate == UINT64_MAX)
        return false;

    *next_deadline = candidate;
    *skipped_periods = periods - 1U;
    return true;
}

/*
 * Compute software-observed delivery lateness and inter-arrival deviation.
 * Jitter here is the absolute deviation of delivered interrupt spacing from
 * one configured period; skipped periods are intentionally visible as a
 * large deviation and are also counted separately by the timer backend.
 */
static inline bool arch_s_timer_measure_delivery(uint64_t deadline,
                                                 uint64_t previous_delivery,
                                                 uint64_t now,
                                                 uint64_t interval,
                                                 uint64_t* lateness,
                                                 uint64_t* jitter)
{
    if (interval == 0U || lateness == NULL || jitter == NULL)
        return false;

    *lateness = now > deadline ? now - deadline : 0U;
    const uint64_t elapsed =
        now >= previous_delivery ? now - previous_delivery : 0U;
    *jitter = elapsed >= interval ? elapsed - interval : interval - elapsed;
    return true;
}

#endif
