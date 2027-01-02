#ifndef ZCLPOS_RT_SCHEDULER_H
#define ZCLPOS_RT_SCHEDULER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Privilege- and platform-neutral, single-hart implicit-deadline EDF core. */
enum {
    RT_SCHEDULER_MAX_TASKS = 8,
    RT_SCHEDULER_MAX_UTILIZATION_PERMILLE = 1000
};

typedef enum {
    RT_SCHEDULER_OK = 0,
    RT_SCHEDULER_EBUSY = -16,
    RT_SCHEDULER_EINVAL = -22,
} RtSchedulerResult;

typedef struct {
    bool used;
    bool job_active;
    /* A blocked task keeps its job and deadline, but is not dispatchable. */
    bool runnable;
    uint64_t period;
    uint64_t budget;
    uint64_t relative_deadline;
    uint64_t next_release;
    uint64_t absolute_deadline;
    uint64_t remaining_budget;
    uint64_t released_jobs;
    uint64_t completed_jobs;
    uint64_t deadline_misses;
    uint64_t budget_exhaustions;
} RtReservation;

typedef struct {
    size_t task_count;
    uint64_t capacity_permille;
    uint64_t period_max;
    uint64_t last_account;
    bool initialized;
    bool active;
    RtReservation tasks[RT_SCHEDULER_MAX_TASKS];
} RtScheduler;

void rt_scheduler_init(RtScheduler* scheduler,
                       size_t task_count,
                       uint64_t capacity_permille,
                       uint64_t period_max);
uint64_t rt_scheduler_charge_permille(uint64_t budget, uint64_t period);
uint64_t rt_scheduler_utilization(const RtScheduler* scheduler);
RtSchedulerResult rt_scheduler_reserve(RtScheduler* scheduler,
                                       size_t task_id,
                                       uint64_t period,
                                       uint64_t budget,
                                       uint64_t relative_deadline);
bool rt_scheduler_all_reserved(const RtScheduler* scheduler);
RtSchedulerResult rt_scheduler_start(RtScheduler* scheduler, uint64_t now);
void rt_scheduler_account(RtScheduler* scheduler,
                          size_t current_task,
                          uint64_t now);
RtSchedulerResult
rt_scheduler_complete(RtScheduler* scheduler, size_t task_id, uint64_t now);

/* Temporarily exclude an admitted, active job from EDF selection. */
RtSchedulerResult rt_scheduler_set_runnable(RtScheduler* scheduler,
                                            size_t task_id,
                                            bool runnable);

/* Returns a bit mask of task IDs whose jobs missed their deadline. */
uint64_t rt_scheduler_refresh(RtScheduler* scheduler, uint64_t now);

/* task_count is the idle-task sentinel. */
size_t rt_scheduler_pick(const RtScheduler* scheduler,
                         size_t current_task,
                         bool voluntary_yield);

/* Returns the earliest release/budget event, bounded by minimum_quantum. */
uint64_t rt_scheduler_next_event(const RtScheduler* scheduler,
                                 uint64_t now,
                                 size_t next_task,
                                 uint64_t minimum_quantum);

#endif
