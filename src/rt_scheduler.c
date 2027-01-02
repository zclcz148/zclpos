#include "types.h"
#include "rt_scheduler.h"

/* Compare wrapping hardware-clock values within the supported half-range. */
static bool
time_before(u64 a, u64 b)
{
    /* Scheduled intervals are required to remain below 2^63 ticks. */
    return ((a - b) >> 63) != 0;
}

static bool
time_reached(u64 now, u64 target)
{
    return !time_before(now, target);
}

static u64
charge(u64 budget, u64 period)
{
    /* Round utilization up; init bounds period to keep this arithmetic safe. */
    return (budget * u64_c(1000) + period - 1) / period;
}

void
rt_scheduler_init(RtScheduler* scheduler,
                  size_t       task_count,
                  u64          capacity_permille,
                  u64          period_max)
{
    if (scheduler == NULL)
        return;
    unsigned char* bytes = (unsigned char*)scheduler;
    for (size_t i = 0; i < sizeof(*scheduler); ++i)
        bytes[i] = 0;
    if (task_count == 0 || task_count > RT_SCHEDULER_MAX_TASKS ||
        capacity_permille == 0 ||
        capacity_permille > RT_SCHEDULER_MAX_UTILIZATION_PERMILLE ||
        period_max == 0 || period_max >= (u64_c(1) << 63) ||
        period_max > UINT64_MAX / u64_c(1001))
        return;
    scheduler->task_count        = task_count;
    scheduler->capacity_permille = capacity_permille;
    scheduler->period_max        = period_max;
    scheduler->initialized       = true;
}

u64
rt_scheduler_charge_permille(u64 budget, u64 period)
{
    if (period == 0 || budget == 0 || budget > period ||
        period > UINT64_MAX / u64_c(1001))
        return 0;
    return charge(budget, period);
}

u64
rt_scheduler_utilization(const RtScheduler* scheduler)
{
    if (scheduler == NULL || !scheduler->initialized)
        return 0;
    u64 used = 0;
    for (size_t i = 0; i < scheduler->task_count; ++i) {
        const RtReservation* reservation = &scheduler->tasks[i];
        if (reservation->used)
            used += charge(reservation->budget, reservation->period);
    }
    return used;
}

RtSchedulerResult
rt_scheduler_reserve(RtScheduler* scheduler,
                     size_t       task_id,
                     u64          period,
                     u64          budget,
                     u64          relative_deadline)
{
    if (scheduler == NULL || !scheduler->initialized ||
        task_id >= scheduler->task_count || period == 0 || budget == 0 ||
        relative_deadline == 0 || budget > relative_deadline ||
        relative_deadline != period || period > scheduler->period_max)
        return RT_SCHEDULER_EINVAL;
    /* Preserve the legacy duplicate-reservation result even after start. */
    if (scheduler->tasks[task_id].used)
        return RT_SCHEDULER_EBUSY;
    if (scheduler->active)
        return RT_SCHEDULER_EBUSY;

    const u64 used   = rt_scheduler_utilization(scheduler);
    const u64 needed = charge(budget, period);
    if (needed > scheduler->capacity_permille ||
        used > scheduler->capacity_permille - needed)
        return RT_SCHEDULER_EBUSY;

    scheduler->tasks[task_id] = (RtReservation){
        .used              = true,
        .job_active        = true,
        .runnable          = true,
        .period            = period,
        .budget            = budget,
        .relative_deadline = relative_deadline,
    };
    return RT_SCHEDULER_OK;
}

bool
rt_scheduler_all_reserved(const RtScheduler* scheduler)
{
    if (scheduler == NULL || !scheduler->initialized)
        return false;
    for (size_t i = 0; i < scheduler->task_count; ++i)
        if (!scheduler->tasks[i].used)
            return false;
    return true;
}

RtSchedulerResult
rt_scheduler_start(RtScheduler* scheduler, u64 now)
{
    if (scheduler == NULL || !scheduler->initialized || scheduler->active ||
        !rt_scheduler_all_reserved(scheduler))
        return RT_SCHEDULER_EINVAL;
    for (size_t i = 0; i < scheduler->task_count; ++i) {
        RtReservation* reservation     = &scheduler->tasks[i];
        reservation->next_release      = now + reservation->period;
        reservation->absolute_deadline = now + reservation->relative_deadline;
        reservation->remaining_budget  = reservation->budget;
        reservation->released_jobs     = 1;
    }
    scheduler->last_account = now;
    scheduler->active       = true;
    return RT_SCHEDULER_OK;
}

void
rt_scheduler_account(RtScheduler* scheduler, size_t current_task, u64 now)
{
    if (scheduler == NULL || !scheduler->initialized || !scheduler->active)
        return;
    const u64 elapsed       = now - scheduler->last_account;
    scheduler->last_account = now;
    /* task_count is the idle sentinel: advance time without charging a job. */
    if (current_task >= scheduler->task_count || elapsed == 0)
        return;

    RtReservation* reservation = &scheduler->tasks[current_task];
    if (!reservation->used || !reservation->job_active ||
        reservation->remaining_budget == 0)
        return;
    if (elapsed >= reservation->remaining_budget) {
        reservation->remaining_budget = 0;
        ++reservation->budget_exhaustions;
    } else {
        reservation->remaining_budget -= elapsed;
    }
}

RtSchedulerResult
rt_scheduler_complete(RtScheduler* scheduler, size_t task_id, u64 now)
{
    if (scheduler == NULL || !scheduler->initialized || !scheduler->active ||
        task_id >= scheduler->task_count)
        return RT_SCHEDULER_EINVAL;
    RtReservation* reservation = &scheduler->tasks[task_id];
    if (!reservation->used || !reservation->job_active)
        return RT_SCHEDULER_EINVAL;

    /* Completion ends this job, but keeps its reservation for later releases.
   */
    rt_scheduler_account(scheduler, task_id, now);
    reservation->job_active = false;
    ++reservation->completed_jobs;
    return RT_SCHEDULER_OK;
}

RtSchedulerResult
rt_scheduler_set_runnable(RtScheduler* scheduler, size_t task_id, bool runnable)
{
    if (scheduler == NULL || !scheduler->initialized || !scheduler->active ||
        task_id >= scheduler->task_count)
        return RT_SCHEDULER_EINVAL;
    RtReservation* reservation = &scheduler->tasks[task_id];
    if (!reservation->used || !reservation->job_active)
        return RT_SCHEDULER_EINVAL;
    reservation->runnable = runnable;
    return RT_SCHEDULER_OK;
}

u64
rt_scheduler_refresh(RtScheduler* scheduler, u64 now)
{
    if (scheduler == NULL || !scheduler->initialized || !scheduler->active)
        return 0;
    u64 missed = 0;
    for (size_t i = 0; i < scheduler->task_count; ++i) {
        RtReservation* reservation = &scheduler->tasks[i];
        if (!reservation->used || !time_reached(now, reservation->next_release))
            continue;

        /* Skip directly to the newest release; do not replay missed periods. */
        const u64 elapsed = now - reservation->next_release;
        const u64 periods = elapsed / reservation->period + 1;
        if (reservation->job_active) {
            /* An unfinished job at its next release is a deadline miss. */
            ++reservation->deadline_misses;
            reservation->job_active  = false;
            reservation->runnable    = false;
            reservation->used        = false;
            missed                  |= u64_c(1) << i;
            continue;
        }

        const u64 latest_release =
            reservation->next_release + (periods - 1) * reservation->period;
        reservation->next_release += periods * reservation->period;
        reservation->absolute_deadline =
            latest_release + reservation->relative_deadline;
        reservation->remaining_budget  = reservation->budget;
        reservation->job_active        = true;
        reservation->runnable          = true;
        reservation->released_jobs    += periods;
    }
    return missed;
}

size_t
rt_scheduler_pick(const RtScheduler* scheduler,
                  size_t             current_task,
                  bool               voluntary_yield)
{
    if (scheduler == NULL || !scheduler->initialized || !scheduler->active)
        return scheduler == NULL ? 0 : scheduler->task_count;
    size_t best          = scheduler->task_count;
    u64    best_deadline = 0;

    for (size_t i = 0; i < scheduler->task_count; ++i) {
        const RtReservation* reservation = &scheduler->tasks[i];
        if (!reservation->used || !reservation->job_active ||
            !reservation->runnable || reservation->remaining_budget == 0 ||
            (voluntary_yield && i == current_task))
            continue;
        /* Equal deadlines retain task-ID order, making ties deterministic. */
        if (best == scheduler->task_count ||
            time_before(reservation->absolute_deadline, best_deadline)) {
            best          = i;
            best_deadline = reservation->absolute_deadline;
        }
    }

    /* Yield only changes ordering when another eligible job exists. */
    if (best == scheduler->task_count && current_task < scheduler->task_count) {
        const RtReservation* current = &scheduler->tasks[current_task];
        if (current->used && current->job_active && current->runnable &&
            current->remaining_budget != 0)
            best = current_task;
    }
    return best;
}

u64
rt_scheduler_next_event(const RtScheduler* scheduler,
                        u64                now,
                        size_t             next_task,
                        u64                minimum_quantum)
{
    if (scheduler == NULL || !scheduler->initialized || !scheduler->active)
        return now + (minimum_quantum == 0 ? 1 : minimum_quantum);

    /* Wake for the earliest of the next release and the selected job's budget
   * end. A running task also gets a minimum-quantum checkpoint for
   * accounting.
   */
    u64  next_event = 0;
    bool have_event = false;
    if (next_task < scheduler->task_count) {
        next_event = now + (minimum_quantum == 0 ? 1 : minimum_quantum);
        have_event = true;
    }
    for (size_t i = 0; i < scheduler->task_count; ++i) {
        const RtReservation* reservation = &scheduler->tasks[i];
        if (reservation->used && time_before(now, reservation->next_release) &&
            (!have_event ||
             time_before(reservation->next_release, next_event))) {
            next_event = reservation->next_release;
            have_event = true;
        }
    }
    if (next_task < scheduler->task_count) {
        const RtReservation* reservation = &scheduler->tasks[next_task];
        if (reservation->job_active && reservation->remaining_budget != 0) {
            const u64 budget_end = now + reservation->remaining_budget;
            if (!have_event || time_before(budget_end, next_event)) {
                next_event = budget_end;
                have_event = true;
            }
        }
    }
    if (!have_event)
        next_event = now + (minimum_quantum == 0 ? 1 : minimum_quantum);
    if (!time_before(now, next_event))
        next_event = now + 1;
    return next_event;
}
