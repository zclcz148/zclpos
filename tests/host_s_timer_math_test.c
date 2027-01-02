#include "../src/arch/riscv/s_timer_math.h"

#include <stdio.h>

static bool expect_advance(uint64_t previous,
                           uint64_t now,
                           uint64_t interval,
                           uint64_t expected_next,
                           uint64_t expected_skipped)
{
    uint64_t next = 0U;
    uint64_t skipped = UINT64_MAX;
    return arch_s_timer_advance_deadline(previous,
                                         now,
                                         interval,
                                         &next,
                                         &skipped) &&
           next == expected_next && skipped == expected_skipped;
}

int main(void)
{
    if (!expect_advance(100U, 90U, 10U, 110U, 0U))
        return 1;
    if (!expect_advance(100U, 100U, 10U, 110U, 0U))
        return 2;
    if (!expect_advance(100U, 125U, 10U, 130U, 2U))
        return 3;
    if (!expect_advance(100U, 130U, 10U, 140U, 3U))
        return 4;

    uint64_t next = 0U;
    uint64_t skipped = 0U;
    if (arch_s_timer_advance_deadline(100U, 100U, 0U, &next, &skipped))
        return 5;
    if (arch_s_timer_advance_deadline(UINT64_MAX - 5U,
                                      UINT64_MAX - 5U,
                                      5U,
                                      &next,
                                      &skipped))
        return 6;
    if (arch_s_timer_advance_deadline(0U, UINT64_MAX, 1U, &next, &skipped))
        return 7;
    if (arch_s_timer_advance_deadline(100U, 100U, 10U, NULL, &skipped))
        return 8;

    uint64_t lateness = UINT64_MAX;
    uint64_t jitter = UINT64_MAX;
    if (!arch_s_timer_measure_delivery(1100U,
                                       1000U,
                                       1100U,
                                       100U,
                                       &lateness,
                                       &jitter) ||
        lateness != 0U || jitter != 0U)
        return 5;
    if (!arch_s_timer_measure_delivery(1100U,
                                       1000U,
                                       1107U,
                                       100U,
                                       &lateness,
                                       &jitter) ||
        lateness != 7U || jitter != 7U)
        return 6;
    if (!arch_s_timer_measure_delivery(1100U,
                                       1000U,
                                       1312U,
                                       100U,
                                       &lateness,
                                       &jitter) ||
        lateness != 212U || jitter != 212U)
        return 7;
    if (arch_s_timer_measure_delivery(1100U,
                                      1000U,
                                      1100U,
                                      0U,
                                      &lateness,
                                      &jitter))
        return 8;

    puts(
        "HOST S-TIMER MATH TEST: PASS phase-locked=PASS missed-period-skip=PASS overflow=PASS disarm-sentinel=PASS lateness=PASS interarrival-jitter=PASS");
    return 0;
}
