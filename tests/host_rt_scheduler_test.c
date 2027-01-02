#include "rt_scheduler.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>

static void test_admission(void)
{
        RtScheduler scheduler;
        rt_scheduler_init(&scheduler, 2, 1000, UINT64_C(1) << 32);
        assert(scheduler.initialized);
        assert(rt_scheduler_reserve(&scheduler, 0, 1000, 300, 1000) ==
               RT_SCHEDULER_OK);
        assert(rt_scheduler_reserve(&scheduler, 0, 1000, 300, 1000) ==
               RT_SCHEDULER_EBUSY);
        assert(rt_scheduler_reserve(&scheduler, 1, 1000, 700, 1000) ==
               RT_SCHEDULER_OK);
        assert(rt_scheduler_utilization(&scheduler) == 1000);
        assert(rt_scheduler_reserve(&scheduler, 1, 1000, 701, 1000) ==
               RT_SCHEDULER_EBUSY);
        assert(rt_scheduler_reserve(&scheduler, 1, 1000, 1, 999) ==
               RT_SCHEDULER_EINVAL); /* implicit deadlines only */
        assert(rt_scheduler_charge_permille(1, 2000) == 1);
        assert(rt_scheduler_charge_permille(1999, 2000) == 1000);
        assert(rt_scheduler_charge_permille(0, 1000) == 0);
        assert(rt_scheduler_charge_permille(1, UINT64_MAX) == 0);
        RtScheduler invalid;
        rt_scheduler_init(&invalid, 1, 1000, UINT64_MAX);
        assert(!invalid.initialized);
        rt_scheduler_init(&invalid, 1, 1001, 1000);
        assert(!invalid.initialized);
}

static void test_edf_accounting_and_completion(void)
{
        RtScheduler scheduler;
        rt_scheduler_init(&scheduler, 2, 1000, 10000);
        assert(rt_scheduler_reserve(&scheduler, 0, 1000, 200, 1000) ==
               RT_SCHEDULER_OK);
        assert(rt_scheduler_reserve(&scheduler, 1, 800, 300, 800) ==
               RT_SCHEDULER_OK);
        assert(rt_scheduler_all_reserved(&scheduler));
        assert(rt_scheduler_start(&scheduler, 100) == RT_SCHEDULER_OK);
        assert(rt_scheduler_start(&scheduler, 100) == RT_SCHEDULER_EINVAL);
        /* Duplicate reservations retain EBUSY after the scheduler is active. */
        assert(rt_scheduler_reserve(&scheduler, 1, 800, 300, 800) ==
               RT_SCHEDULER_EBUSY);
        assert(rt_scheduler_reserve(&scheduler, 0, 1000, 200, 1000) ==
               RT_SCHEDULER_EBUSY);
        assert(rt_scheduler_pick(&scheduler, 0, false) == 1);
        assert(rt_scheduler_set_runnable(&scheduler, 1, false) ==
               RT_SCHEDULER_OK);
        assert(!scheduler.tasks[1].runnable);
        assert(rt_scheduler_pick(&scheduler, 0, false) == 0);
        assert(rt_scheduler_set_runnable(&scheduler, 0, false) ==
               RT_SCHEDULER_OK);
        assert(rt_scheduler_pick(&scheduler, 0, false) == scheduler.task_count);
        assert(rt_scheduler_set_runnable(&scheduler, 0, true) ==
               RT_SCHEDULER_OK);
        assert(rt_scheduler_set_runnable(&scheduler, 1, true) ==
               RT_SCHEDULER_OK);
        assert(rt_scheduler_pick(&scheduler, 1, false) == 1);
        assert(rt_scheduler_pick(&scheduler, 1, true) == 0);

        rt_scheduler_account(&scheduler, 1, 250);
        assert(scheduler.tasks[1].remaining_budget == 150);
        assert(rt_scheduler_complete(&scheduler, 1, 300) == RT_SCHEDULER_OK);
        assert(scheduler.tasks[1].remaining_budget == 100);
        assert(scheduler.tasks[1].completed_jobs == 1);
        assert(!scheduler.tasks[1].job_active);
        assert(rt_scheduler_complete(&scheduler, 1, 301) ==
               RT_SCHEDULER_EINVAL);
}

static void test_budget_exhaustion_and_idle(void)
{
        RtScheduler scheduler;
        rt_scheduler_init(&scheduler, 1, 1000, 10000);
        assert(rt_scheduler_reserve(&scheduler, 0, 1000, 100, 1000) ==
               RT_SCHEDULER_OK);
        assert(rt_scheduler_start(&scheduler, 0) == RT_SCHEDULER_OK);
        rt_scheduler_account(&scheduler, 0, 99);
        assert(scheduler.tasks[0].remaining_budget == 1);
        rt_scheduler_account(&scheduler, 0, 101);
        assert(scheduler.tasks[0].remaining_budget == 0);
        assert(scheduler.tasks[0].budget_exhaustions == 1);
        assert(rt_scheduler_pick(&scheduler, 0, false) == 1);
        assert(rt_scheduler_next_event(&scheduler, 101, 1, 50) == 1000);
        assert(rt_scheduler_next_event(&scheduler, 101, 1, 0) == 1000);
}

static void test_release_catchup_and_deadline_miss(void)
{
        RtScheduler scheduler;
        rt_scheduler_init(&scheduler, 2, 1000, 10000);
        assert(rt_scheduler_reserve(&scheduler, 0, 100, 20, 100) ==
               RT_SCHEDULER_OK);
        assert(rt_scheduler_reserve(&scheduler, 1, 200, 20, 200) ==
               RT_SCHEDULER_OK);
        assert(rt_scheduler_start(&scheduler, 1000) == RT_SCHEDULER_OK);

        assert(rt_scheduler_complete(&scheduler, 0, 1020) == RT_SCHEDULER_OK);
        assert(rt_scheduler_complete(&scheduler, 1, 1100) == RT_SCHEDULER_OK);
        assert(rt_scheduler_refresh(&scheduler, 1350) == 0);
        assert(scheduler.tasks[0].released_jobs == 4);
        assert(scheduler.tasks[0].next_release == 1400);
        assert(scheduler.tasks[0].absolute_deadline == 1400);
        assert(scheduler.tasks[0].job_active);

        const uint64_t missed = rt_scheduler_refresh(&scheduler, 1400);
        assert(missed == ((UINT64_C(1) << 0) | (UINT64_C(1) << 1)));
        assert(scheduler.tasks[0].deadline_misses == 1);
        assert(!scheduler.tasks[0].used);
        assert(!scheduler.tasks[1].used);
}

static void test_timer_event_and_wraparound(void)
{
        RtScheduler scheduler;
        rt_scheduler_init(&scheduler, 1, 1000, 10000);
        assert(rt_scheduler_reserve(&scheduler, 0, 100, 20, 100) ==
               RT_SCHEDULER_OK);
        const uint64_t start = UINT64_MAX - 49;
        assert(rt_scheduler_start(&scheduler, start) == RT_SCHEDULER_OK);
        assert(rt_scheduler_next_event(&scheduler, start, 0, 50) == start + 20);
        assert(rt_scheduler_next_event(&scheduler, start + 10, 0, 50) ==
               start + 30);
        assert(rt_scheduler_next_event(&scheduler, start + 10, 1, 50) ==
               start + 100);
}

int main(void)
{
        test_admission();
        test_edf_accounting_and_completion();
        test_budget_exhaustion_and_idle();
        test_release_catchup_and_deadline_miss();
        test_timer_event_and_wraparound();
        puts("HOST RT SCHEDULER TEST: PASS admission=PASS edf=PASS accounting=PASS completion=PASS budget=PASS release-catchup=PASS deadline-miss=PASS timer=PASS");
        return 0;
}
