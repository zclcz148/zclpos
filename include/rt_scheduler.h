#ifndef ZCLPOS_RT_SCHEDULER_H
#define ZCLPOS_RT_SCHEDULER_H

#include <stdbool.h>
#include <stddef.h>
#include "types.h"

/* Privilege- and platform-neutral, single-hart implicit-deadline EDF core. */
enum {
    RT_SCHEDULER_MAX_TASKS                = 8,
    RT_SCHEDULER_MAX_UTILIZATION_PERMILLE = 1000
};

typedef enum {
    RT_SCHEDULER_OK     = 0,
    RT_SCHEDULER_EBUSY  = -16,
    RT_SCHEDULER_EINVAL = -22,
} RtSchedulerResult;

typedef struct {
    bool used;
    bool job_active;
    /* A blocked task keeps its job and deadline, but is not dispatchable. */
    bool runnable;
    u64  period;
    u64  budget;
    u64  relative_deadline;
    u64  next_release;
    u64  absolute_deadline;
    u64  remaining_budget;
    u64  released_jobs;
    u64  completed_jobs;
    u64  deadline_misses;
    u64  budget_exhaustions;
} RtReservation;

typedef struct {
    size_t        task_count;
    u64           capacity_permille;
    u64           period_max;
    u64           last_account;
    bool          initialized;
    bool          active;
    RtReservation tasks[RT_SCHEDULER_MAX_TASKS];
} RtScheduler;

void rt_scheduler_init(RtScheduler* scheduler,
                       size_t       task_count,
                       u64          capacity_permille,
                       u64          period_max);
u64  rt_scheduler_charge_permille(u64 budget, u64 period);
u64  rt_scheduler_utilization(const RtScheduler* scheduler);

RtSchedulerResult rt_scheduler_reserve(RtScheduler* scheduler,
                                       size_t       task_id,
                                       u64          period,
                                       u64          budget,
                                       u64          relative_deadline);
RtSchedulerResult rt_scheduler_start(RtScheduler* scheduler, u64 now);

bool rt_scheduler_all_reserved(const RtScheduler* scheduler);
void rt_scheduler_account(RtScheduler* scheduler, size_t current_task, u64 now);

RtSchedulerResult
rt_scheduler_complete(RtScheduler* scheduler, size_t task_id, u64 now);

/* Temporarily exclude an admitted, active job from EDF selection. */
RtSchedulerResult rt_scheduler_set_runnable(RtScheduler* scheduler,
                                            size_t       task_id,
                                            bool         runnable);

/* Returns a bit mask of task IDs whose jobs missed their deadline. */
u64 rt_scheduler_refresh(RtScheduler* scheduler, u64 now);

/* task_count is the idle-task sentinel. */
size_t rt_scheduler_pick(const RtScheduler* scheduler,
                         size_t             current_task,
                         bool               voluntary_yield);

/* Returns the earliest release/budget event, bounded by minimum_quantum. */
u64 rt_scheduler_next_event(const RtScheduler* scheduler,
                            u64                now,
                            size_t             next_task,
                            u64                minimum_quantum);

#endif
