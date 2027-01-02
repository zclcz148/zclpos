#include "arch/s_task.h"

#include "arch/irq.h"
#include "arch/s_timer.h"

#define ARCH_S_WAIT_QUEUE_MAGIC UINT64_C(0x5a434c5057414954) /* ZCLPWAIT */

static ArchSTask* task_head;
static ArchSTask* task_tail;
static ArchSTask* current_task;
static ArchSTask* idle_task;
static size_t task_count;
static RtScheduler edf_scheduler;
static bool edf_enabled;
static bool edf_started;
static uint64_t edf_admitted_utilization;
static bool scheduler_initialized;
static bool scheduler_started;
static bool timer_preemption_enabled;
static volatile uint64_t timer_preemption_count;
static uint64_t context_switch_count;
static uint64_t max_schedule_decision_ticks;
static uint64_t total_schedule_decision_ticks;
static uint64_t schedule_decision_count;

static bool wait_queue_pointer_valid(const ArchSWaitQueue* queue)
{
        return queue != NULL &&
               (((uintptr_t)queue & (_Alignof(ArchSWaitQueue) - 1U)) == 0U);
}

static bool wait_queue_valid(const ArchSWaitQueue* queue)
{
        if (!wait_queue_pointer_valid(queue) ||
            queue->magic != ARCH_S_WAIT_QUEUE_MAGIC)
                return false;
        if ((queue->head == NULL) != (queue->tail == NULL) ||
            (queue->head == NULL) != (queue->waiter_count == 0U))
                return false;
        return true;
}

static uint64_t saturating_add_u64(uint64_t left, uint64_t right)
{
        return right > UINT64_MAX - left ? UINT64_MAX : left + right;
}

static uint64_t schedule_measure_begin(void)
{
        uint64_t now;
        return arch_s_timer_is_armed() && arch_s_timer_read_time(&now) ?
                       now :
                       UINT64_MAX;
}

static void schedule_measure_end(uint64_t start)
{
        if (start == UINT64_MAX)
                return;
        uint64_t end;
        if (!arch_s_timer_read_time(&end) || end < start)
                return;
        const uint64_t elapsed = end - start;
        if (elapsed > max_schedule_decision_ticks)
                max_schedule_decision_ticks = elapsed;
        total_schedule_decision_ticks =
                saturating_add_u64(total_schedule_decision_ticks, elapsed);
        if (schedule_decision_count != UINT64_MAX)
                ++schedule_decision_count;
}

static void account_task_runtime(ArchSTask* task)
{
        if (task == NULL || !task->run_time_valid)
                return;
        uint64_t now;
        if (!arch_s_timer_read_time(&now) || now < task->run_start_time) {
                task->run_time_valid = false;
                return;
        }
        const uint64_t elapsed = now - task->run_start_time;
        task->runtime_ticks = saturating_add_u64(task->runtime_ticks, elapsed);
        if (elapsed > task->max_run_ticks)
                task->max_run_ticks = elapsed;
        task->run_time_valid = false;
}

static bool task_pointer_valid(const ArchSTask* task)
{
        return task != NULL &&
               (((uintptr_t)task & (_Alignof(ArchSTask) - 1U)) == 0U);
}

static bool task_stack_contains_sp(const ArchSTask* task,
                                   const ArchSTrapFrame* frame)
{
        if (task == NULL || frame == NULL ||
            task->stack_size > UINTPTR_MAX - task->stack_base)
                return false;
        const uintptr_t stack_end = task->stack_base + task->stack_size;
        const uintptr_t stack_pointer = (uintptr_t)frame->x[2];
        return (stack_pointer & (ARCH_S_TRAP_FRAME_ALIGNMENT - 1U)) == 0U &&
               stack_pointer >= task->stack_base && stack_pointer <= stack_end;
}

static bool task_context_valid(const ArchSTask* task)
{
        return task != NULL && task->context.valid &&
               task_stack_contains_sp(task, &task->context.frame);
}

static bool task_is_member(const ArchSTask* task)
{
        const ArchSTask* cursor = task_head;
        for (size_t i = 0; i < task_count; ++i) {
                if (cursor == task)
                        return true;
                cursor = cursor->next;
        }
        return false;
}

static bool wait_queue_can_enqueue(const ArchSWaitQueue* queue,
                                   const ArchSTask* task)
{
        if (!wait_queue_valid(queue) || !task_pointer_valid(task) ||
            !task_is_member(task) || task->state != ARCH_S_TASK_RUNNING ||
            task->wait_queue != NULL || task->wait_next != NULL ||
            queue->waiter_count >= task_count)
                return false;
        if (queue->tail != NULL && (!task_pointer_valid(queue->tail) ||
                                    queue->tail->wait_queue != queue ||
                                    queue->tail->state != ARCH_S_TASK_BLOCKED ||
                                    queue->tail->wait_next != NULL))
                return false;
        return true;
}

static bool wait_queue_enqueue(ArchSWaitQueue* queue, ArchSTask* task)
{
        if (!wait_queue_can_enqueue(queue, task))
                return false;
        task->wait_queue = queue;
        task->wait_next = NULL;
        if (queue->tail == NULL)
                queue->head = task;
        else
                queue->tail->wait_next = task;
        queue->tail = task;
        ++queue->waiter_count;
        return true;
}

static ArchSTask* wait_queue_pop(ArchSWaitQueue* queue)
{
        if (!wait_queue_valid(queue) || queue->head == NULL)
                return NULL;
        ArchSTask* task = queue->head;
        if (!task_pointer_valid(task) || !task_is_member(task) ||
            task->wait_queue != queue || task->state != ARCH_S_TASK_BLOCKED ||
            queue->waiter_count == 0U)
                return NULL;
        queue->head = task->wait_next;
        if (queue->head == NULL)
                queue->tail = NULL;
        --queue->waiter_count;
        task->wait_queue = NULL;
        task->wait_next = NULL;
        return task;
}

static bool wait_queue_remove_task(ArchSTask* task)
{
        if (!task_pointer_valid(task) || task->wait_queue == NULL)
                return false;
        ArchSWaitQueue* queue = task->wait_queue;
        if (!wait_queue_valid(queue) || queue->waiter_count == 0U)
                return false;

        ArchSTask* previous = NULL;
        ArchSTask* cursor = queue->head;
        for (size_t i = 0; i < queue->waiter_count && cursor != NULL; ++i) {
                if (cursor == task) {
                        if (previous == NULL)
                                queue->head = cursor->wait_next;
                        else
                                previous->wait_next = cursor->wait_next;
                        if (queue->tail == cursor)
                                queue->tail = previous;
                        --queue->waiter_count;
                        cursor->wait_queue = NULL;
                        cursor->wait_next = NULL;
                        return true;
                }
                previous = cursor;
                cursor = cursor->wait_next;
        }
        return false;
}

static ArchSTask* find_ready_after(const ArchSTask* after)
{
        if (task_head == NULL || task_count == 0U)
                return NULL;

        ArchSTask* cursor = after == NULL || after == idle_task ? task_head :
                                                                  after->next;
        for (size_t i = 0; i < task_count; ++i) {
                if (cursor->state == ARCH_S_TASK_READY)
                        return cursor;
                cursor = cursor->next;
        }
        return NULL;
}

static ArchSTrapFrame* select_task(ArchSTask* task)
{
        if (task == NULL)
                return NULL;
        ArchSTrapFrame* frame = arch_s_trap_task_context_frame(&task->context);
        if (frame == NULL)
                return NULL;
        task->state = task == idle_task ? ARCH_S_TASK_IDLE_RUNNING :
                                          ARCH_S_TASK_RUNNING;
        if (task->dispatch_count != UINT64_MAX)
                ++task->dispatch_count;
        uint64_t now;
        task->run_time_valid = arch_s_timer_is_armed() &&
                               arch_s_timer_read_time(&now);
        if (task->run_time_valid)
                task->run_start_time = now;
        current_task = task;
        return frame;
}

bool arch_s_task_init(ArchSTask* task, void* stack, size_t stack_size,
                      ArchSTaskEntry entry, void* argument)
{
        if (!task_pointer_valid(task) || stack == NULL || stack_size < 16U ||
            entry == NULL || scheduler_started ||
            (scheduler_initialized &&
             (task == idle_task || task_is_member(task))))
                return false;

        const uintptr_t stack_base = (uintptr_t)stack;
        if (stack_size > UINTPTR_MAX - stack_base)
                return false;
        const uintptr_t stack_end = stack_base + (uintptr_t)stack_size;
        const uintptr_t stack_top =
                stack_end & ~((uintptr_t)ARCH_S_TRAP_FRAME_ALIGNMENT - 1U);
        if (stack_top <= stack_base || stack_top - stack_base < 16U)
                return false;

        arch_s_trap_task_context_init(&task->context);
        if (!arch_s_trap_task_context_init_entry(
                    &task->context, (uintptr_t)entry, stack_top,
                    (uintptr_t)argument,
                    (uintptr_t)arch_s_task_exit_trampoline))
                return false;

        task->stack_base = stack_base;
        task->stack_size = stack_size;
        task->state = ARCH_S_TASK_CREATED;
        task->next = NULL;
        task->dispatch_count = 0U;
        task->runtime_ticks = 0U;
        task->max_run_ticks = 0U;
        task->run_start_time = 0U;
        task->run_time_valid = false;
        task->scheduler_id = SIZE_MAX;
        task->mutexes_held = 0U;
        task->wait_queue = NULL;
        task->wait_next = NULL;
        return true;
}

bool arch_s_scheduler_init(void)
{
        if (scheduler_started || task_count != 0U || idle_task != NULL)
                return false;
        task_head = NULL;
        task_tail = NULL;
        current_task = NULL;
        idle_task = NULL;
        task_count = 0U;
        scheduler_initialized = true;
        scheduler_started = false;
        edf_enabled = false;
        edf_started = false;
        edf_admitted_utilization = 0U;
        timer_preemption_enabled = false;
        timer_preemption_count = 0U;
        context_switch_count = 0U;
        max_schedule_decision_ticks = 0U;
        total_schedule_decision_ticks = 0U;
        schedule_decision_count = 0U;
        return true;
}

bool arch_s_scheduler_enable_edf(uint64_t capacity_permille,
                                 uint64_t period_max)
{
        if (!scheduler_initialized || scheduler_started || edf_enabled ||
            task_count == 0U || task_count > RT_SCHEDULER_MAX_TASKS)
                return false;
        rt_scheduler_init(&edf_scheduler, task_count, capacity_permille,
                          period_max);
        if (!edf_scheduler.initialized)
                return false;
        edf_enabled = true;
        return true;
}

bool arch_s_task_set_reservation(ArchSTask* task, uint64_t period,
                                 uint64_t budget)
{
        if (!edf_enabled || scheduler_started || !task_pointer_valid(task) ||
            !task_is_member(task) || task->scheduler_id != SIZE_MAX)
                return false;
        size_t id = 0U;
        ArchSTask* cursor = task_head;
        while (cursor != task && id < task_count) {
                cursor = cursor->next;
                ++id;
        }
        if (id >= task_count)
                return false;
        const RtSchedulerResult result = rt_scheduler_reserve(
                &edf_scheduler, id, period, budget, period);
        if (result != RT_SCHEDULER_OK)
                return false;
        task->scheduler_id = id;
        edf_admitted_utilization = rt_scheduler_utilization(&edf_scheduler);
        return true;
}

bool arch_s_scheduler_get_reservation(const ArchSTask* task,
                                      RtReservation* reservation_out)
{
        if (!edf_enabled || !task_pointer_valid(task) ||
            reservation_out == NULL || !task_is_member(task) ||
            task->scheduler_id >= task_count)
                return false;
        *reservation_out = edf_scheduler.tasks[task->scheduler_id];
        return true;
}

uint64_t arch_s_scheduler_edf_utilization_permille(void)
{
        return edf_enabled ? edf_admitted_utilization : 0U;
}

bool arch_s_scheduler_add_task(ArchSTask* task)
{
        if (!scheduler_initialized || scheduler_started ||
            !task_pointer_valid(task) || task->state != ARCH_S_TASK_CREATED ||
            !task_context_valid(task) || task->next != NULL ||
            task_is_member(task) || task_count == SIZE_MAX)
                return false;

        if (task_head == NULL) {
                task_head = task;
                task_tail = task;
                task->next = task;
        } else {
                task->next = task_head;
                task_tail->next = task;
                task_tail = task;
        }
        task->state = ARCH_S_TASK_READY;
        ++task_count;
        return true;
}

bool arch_s_scheduler_set_idle_task(ArchSTask* task)
{
        if (!scheduler_initialized || scheduler_started || idle_task != NULL ||
            !task_pointer_valid(task) || task->state != ARCH_S_TASK_CREATED ||
            !task_context_valid(task) || task->next != NULL ||
            task_is_member(task))
                return false;

        idle_task = task;
        task->state = ARCH_S_TASK_IDLE_READY;
        return true;
}

bool arch_s_scheduler_enable_timer_preemption(void)
{
        if (!scheduler_initialized || scheduler_started ||
            (task_count == 0U && idle_task == NULL) ||
            timer_preemption_enabled || !arch_s_timer_is_armed())
                return false;

        ArchSTask* task = task_head;
        for (size_t i = 0; i < task_count; ++i) {
                task->context.frame.sstatus |= ARCH_S_STATUS_SPIE;
                task = task->next;
        }
        if (idle_task != NULL)
                idle_task->context.frame.sstatus |= ARCH_S_STATUS_SPIE;

        timer_preemption_enabled = true;
        return true;
}

uint64_t arch_s_scheduler_preemption_count(void)
{
        return timer_preemption_count;
}

uint64_t arch_s_scheduler_context_switch_count(void)
{
        return context_switch_count;
}

uint64_t arch_s_scheduler_max_decision_ticks(void)
{
        return max_schedule_decision_ticks;
}

uint64_t arch_s_scheduler_total_decision_ticks(void)
{
        return total_schedule_decision_ticks;
}

uint64_t arch_s_scheduler_decision_count(void)
{
        return schedule_decision_count;
}

/* EDF IDs follow insertion order in the scheduler's circular task list. */
static ArchSTask* edf_task_from_id(size_t id)
{
        if (id >= task_count)
                return NULL;
        ArchSTask* cursor = task_head;
        for (size_t i = 0; i < id; ++i)
                cursor = cursor->next;
        return cursor;
}

static bool edf_arm_next_event(uint64_t now, size_t next_id)
{
        const uint64_t deadline = rt_scheduler_next_event(
                &edf_scheduler, now, next_id, edf_scheduler.period_max);
        return arch_s_timer_set_deadline(deadline);
}

static ArchSTask* edf_select_next(size_t current_id, bool voluntary_yield,
                                  uint64_t now)
{
        const size_t next_id =
                rt_scheduler_pick(&edf_scheduler, current_id, voluntary_yield);
        if (next_id >= task_count) {
                if (idle_task == NULL || idle_task->state == ARCH_S_TASK_DEAD)
                        return NULL;
                if (!edf_arm_next_event(now, task_count))
                        return NULL;
                return idle_task;
        }
        ArchSTask* next = edf_task_from_id(next_id);
        if (next == NULL || !edf_arm_next_event(now, next_id))
                return NULL;
        return next;
}

/* Translate policy-level releases/misses into architecture task states. */
static bool edf_update_releases(uint64_t now)
{
        const uint64_t missed = rt_scheduler_refresh(&edf_scheduler, now);
        for (size_t i = 0; i < task_count; ++i) {
                ArchSTask* task = edf_task_from_id(i);
                if (task == NULL)
                        return false;
                const RtReservation* reservation = &edf_scheduler.tasks[i];
                if ((missed & (UINT64_C(1) << i)) != 0U) {
                        /* A missed task cannot leave a mutex with a dead owner pointer. */
                        if (task->mutexes_held != 0U)
                                return false;
                        if (task->wait_queue != NULL &&
                            !wait_queue_remove_task(task))
                                return false;
                        task->state = ARCH_S_TASK_DEAD;
                        arch_s_trap_task_context_invalidate(&task->context);
                } else if (reservation->used && reservation->job_active &&
                           task->state == ARCH_S_TASK_WAITING) {
                        task->state = ARCH_S_TASK_READY;
                }
        }
        return true;
}

ArchSTask* arch_s_scheduler_current_task(void)
{
        const ArchIrqState irq_state = arch_irq_save();
        ArchSTask* task = current_task;
        if (task == idle_task || task == NULL ||
            task->state != ARCH_S_TASK_RUNNING)
                task = NULL;
        arch_irq_restore(irq_state);
        return task;
}

ArchSTrapFrame* arch_s_scheduler_first_frame(void)
{
        if (!scheduler_initialized || scheduler_started ||
            (task_count == 0U && idle_task == NULL) ||
            (timer_preemption_enabled && !arch_s_timer_is_armed()))
                return NULL;

        ArchSTask* first;
        if (edf_enabled) {
                uint64_t now;
                if (!rt_scheduler_all_reserved(&edf_scheduler) ||
                    !arch_s_timer_is_armed() || !arch_s_timer_read_time(&now) ||
                    rt_scheduler_start(&edf_scheduler, now) != RT_SCHEDULER_OK)
                        return NULL;
                edf_started = true;
                const size_t first_id =
                        rt_scheduler_pick(&edf_scheduler, task_count, false);
                first = first_id < task_count ? edf_task_from_id(first_id) :
                                                idle_task;
                if (first == NULL ||
                    !edf_arm_next_event(
                            now, first_id < task_count ? first_id : task_count))
                        return NULL;
        } else {
                first = find_ready_after(NULL);
                if (first == NULL)
                        first = idle_task;
        }
        if (first == NULL)
                return NULL;
        ArchSTrapFrame* frame = select_task(first);
        if (frame == NULL) {
                first->state = first == idle_task ? ARCH_S_TASK_IDLE_READY :
                                                    ARCH_S_TASK_READY;
                current_task = NULL;
                return NULL;
        }
        scheduler_started = true;
        return frame;
}

_Noreturn void arch_s_scheduler_start(void)
{
        ArchSTrapFrame* first = arch_s_scheduler_first_frame();
        if (first == NULL) {
                for (;;) {
#if defined(__riscv)
                        __asm__ volatile("wfi");
#endif
                }
        }
        arch_s_trap_start_first_task(first);
}

void arch_s_task_job_complete(void)
{
#if defined(__riscv)
        __asm__ volatile("li a6, 2\n\tli a7, 0x5a434c50\n"
                         ".option push\n\t.option norvc\n\tebreak\n"
                         ".option pop" ::
                                 : "a6", "a7", "memory");
#endif
}

bool arch_s_wait_queue_init(ArchSWaitQueue* queue)
{
        if (!wait_queue_pointer_valid(queue))
                return false;
        const ArchIrqState irq_state = arch_irq_save();
        /* Objects are zero-initialized before first use; never reset a live queue.
   */
        if (queue->magic == ARCH_S_WAIT_QUEUE_MAGIC) {
                arch_irq_restore(irq_state);
                return false;
        }
        queue->head = NULL;
        queue->tail = NULL;
        queue->waiter_count = 0U;
        queue->magic = ARCH_S_WAIT_QUEUE_MAGIC;
        arch_irq_restore(irq_state);
        return true;
}

size_t arch_s_wait_queue_waiter_count(const ArchSWaitQueue* queue)
{
        if (!wait_queue_pointer_valid(queue))
                return 0U;
        const ArchIrqState irq_state = arch_irq_save();
        const size_t count = wait_queue_valid(queue) ? queue->waiter_count : 0U;
        arch_irq_restore(irq_state);
        return count;
}

void arch_s_task_block(ArchSWaitQueue* queue)
{
#if defined(__riscv)
        register uintptr_t a0 __asm__("a0") = (uintptr_t)queue;
        register uintptr_t a6 __asm__("a6") = ARCH_S_TASK_SYSCALL_BLOCK;
        register uintptr_t a7 __asm__("a7") = ARCH_S_TASK_TRAP_MAGIC;
        __asm__ volatile(
                ".option push\n\t.option norvc\n\tebreak\n\t.option pop"
                : "+r"(a0)
                : "r"(a6), "r"(a7)
                : "memory");
#else
        (void)queue;
#endif
}

static bool wait_queue_task_wakeable(const ArchSTask* task)
{
        if (task == NULL || task->state != ARCH_S_TASK_BLOCKED ||
            task->wait_queue == NULL || !task_is_member(task))
                return false;
        if (!edf_started)
                return true;
        if (task->scheduler_id >= task_count)
                return false;
        const RtReservation* reservation =
                &edf_scheduler.tasks[task->scheduler_id];
        return reservation->used && reservation->job_active;
}

static size_t wait_queue_wake(ArchSWaitQueue* queue, bool wake_all)
{
        if (!wait_queue_pointer_valid(queue))
                return 0U;
        const ArchIrqState irq_state = arch_irq_save();
        size_t awakened = 0U;
        if (wait_queue_valid(queue)) {
                while (queue->head != NULL) {
                        ArchSTask* candidate = queue->head;
                        if (!wait_queue_task_wakeable(candidate))
                                break;
                        if (edf_started &&
                            rt_scheduler_set_runnable(&edf_scheduler,
                                                      candidate->scheduler_id,
                                                      true) != RT_SCHEDULER_OK)
                                break;
                        ArchSTask* task = wait_queue_pop(queue);
                        if (task == NULL)
                                break;
                        task->state = ARCH_S_TASK_READY;
                        ++awakened;
                        if (!wake_all)
                                break;
                }
        }
        arch_irq_restore(irq_state);
        return awakened;
}

size_t arch_s_wait_queue_wake_one(ArchSWaitQueue* queue)
{
        return wait_queue_wake(queue, false);
}

size_t arch_s_wait_queue_wake_all(ArchSWaitQueue* queue)
{
        return wait_queue_wake(queue, true);
}

void arch_s_task_yield(void)
{
#if defined(__riscv)
        __asm__ volatile("li a6, 0\n\tli a7, 0x5a434c50\n"
                         ".option push\n\t.option norvc\n\tebreak\n"
                         ".option pop" ::
                                 : "a6", "a7", "memory");
#endif
}

_Noreturn void arch_s_task_exit_trampoline(void)
{
#if defined(__riscv)
        __asm__ volatile("li a6, 1\n\tli a7, 0x5a434c50\n"
                         ".option push\n\t.option norvc\n\tebreak\n"
                         ".option pop" ::
                                 : "a6", "a7", "memory");
        for (;;)
                __asm__ volatile("wfi");
#else
        for (;;) {
        }
#endif
}

ArchSTrapFrame* arch_s_trap_handle_interrupt(ArchSTrapFrame* frame)
{
        if (frame == NULL ||
            frame->scause != (ARCH_S_TRAP_INTERRUPT_BIT | UINT64_C(5)) ||
            !scheduler_started || current_task == NULL ||
            !timer_preemption_enabled || !arch_s_timer_handle_interrupt())
                return NULL;

        if (edf_enabled && edf_started) {
                const uint64_t measure_start = schedule_measure_begin();
                uint64_t now;
                if (!arch_s_timer_read_time(&now))
                        return NULL;
                ArchSTask* previous = current_task;
                const size_t previous_id = previous == idle_task ?
                                                   task_count :
                                                   previous->scheduler_id;
                if (!task_stack_contains_sp(previous, frame) ||
                    !arch_s_trap_task_context_save(&previous->context, frame))
                        return NULL;
                /* Save first: release processing may invalidate a missed task's
     * context. */
                /* Advance the global accounting baseline even while idle.  Passing
     * the idle sentinel updates last_account without charging a task.
     * Otherwise idle time is incorrectly charged to the next EDF job.
     */
                rt_scheduler_account(&edf_scheduler, previous_id, now);
                if (previous == idle_task)
                        previous->state = ARCH_S_TASK_IDLE_READY;
                if (!edf_update_releases(now))
                        return NULL;
                if (previous != idle_task &&
                    previous->state != ARCH_S_TASK_DEAD) {
                        const RtReservation* reservation =
                                &edf_scheduler.tasks[previous_id];
                        previous->state =
                                reservation->used && reservation->job_active &&
                                                reservation->remaining_budget !=
                                                        0U ?
                                        ARCH_S_TASK_READY :
                                        ARCH_S_TASK_WAITING;
                }
                const size_t current_id = previous_id;
                ArchSTask* next = edf_select_next(current_id, false, now);
                if (next == NULL)
                        return NULL;
                if (next != previous) {
                        if (timer_preemption_count != UINT64_MAX)
                                ++timer_preemption_count;
                        if (context_switch_count != UINT64_MAX)
                                ++context_switch_count;
                }
                ArchSTrapFrame* next_frame = select_task(next);
                if (next_frame == NULL)
                        return NULL;
                schedule_measure_end(measure_start);
                return next_frame;
        }

        /* Legacy round-robin mode stops its periodic source in idle. */
        if (current_task == idle_task) {
                return arch_s_timer_stop() ? frame : NULL;
        }

        ArchSTask* previous = current_task;
        if (!task_stack_contains_sp(previous, frame))
                return NULL;
        const uint64_t measure_start = schedule_measure_begin();
        account_task_runtime(previous);
        if (!arch_s_trap_task_context_save(&previous->context, frame))
                return NULL;
        previous->state = ARCH_S_TASK_READY;

        ArchSTask* next = find_ready_after(previous);
        /* A sole runnable task must not be displaced by idle on a timer tick. */
        if (next == NULL && previous->state == ARCH_S_TASK_READY)
                next = previous;
        if (next == NULL && idle_task != NULL &&
            idle_task->state == ARCH_S_TASK_IDLE_READY)
                next = idle_task;
        if (next == NULL)
                return NULL;

        if (next != previous) {
                if (timer_preemption_count != UINT64_MAX)
                        ++timer_preemption_count;
                if (context_switch_count != UINT64_MAX)
                        ++context_switch_count;
        }

        ArchSTrapFrame* next_frame = select_task(next);
        if (next_frame == NULL) {
                next->state = next == idle_task ? ARCH_S_TASK_IDLE_READY :
                                                  ARCH_S_TASK_READY;
                current_task = NULL;
                return NULL;
        }
        schedule_measure_end(measure_start);
        return next_frame;
}

ArchSTrapFrame* arch_s_trap_handle_exception(ArchSTrapFrame* frame)
{
        if (frame == NULL || frame->scause != UINT64_C(3) ||
            !scheduler_started || current_task == NULL)
                return NULL;

        if (frame->x[17] != ARCH_S_TASK_TRAP_MAGIC)
                return NULL; /* a7 */
        const uint64_t service = frame->x[16]; /* a6 */
        if (service != ARCH_S_TASK_SYSCALL_YIELD &&
            service != ARCH_S_TASK_SYSCALL_EXIT &&
            service != ARCH_S_TASK_SYSCALL_JOB_COMPLETE &&
            service != ARCH_S_TASK_SYSCALL_BLOCK)
                return NULL;
        if (frame->sepc > UINT64_MAX - UINT64_C(4))
                return NULL;

        ArchSTask* previous = current_task;
        /* Mutex ownership is not recoverable; exiting while holding one is fatal.
   */
        if (service == ARCH_S_TASK_SYSCALL_EXIT && previous != idle_task &&
            previous->mutexes_held != 0U)
                return NULL;
        const uint64_t measure_start = schedule_measure_begin();
        account_task_runtime(previous);
        if (edf_enabled && edf_started) {
                uint64_t now;
                if (previous == idle_task || !arch_s_timer_read_time(&now) ||
                    !task_stack_contains_sp(previous, frame) ||
                    (service == ARCH_S_TASK_SYSCALL_BLOCK &&
                     !wait_queue_can_enqueue(
                             (ArchSWaitQueue*)(uintptr_t)frame->x[10],
                             previous)) ||
                    !arch_s_trap_task_context_save(&previous->context, frame))
                        return NULL;
                /* The syscall EBREAK is emitted with .option norvc, so it is 4 bytes.
     */
                previous->context.frame.sepc = frame->sepc + UINT64_C(4);
                const size_t previous_id = previous->scheduler_id;
                if (previous_id >= task_count)
                        return NULL;
                rt_scheduler_account(&edf_scheduler, previous_id, now);
                if (service == ARCH_S_TASK_SYSCALL_JOB_COMPLETE) {
                        /* Keep the saved context: this task resumes at its next release. */
                        if (rt_scheduler_complete(&edf_scheduler, previous_id,
                                                  now) != RT_SCHEDULER_OK)
                                return NULL;
                        previous->state = ARCH_S_TASK_WAITING;
                } else if (service == ARCH_S_TASK_SYSCALL_EXIT) {
                        /* Permanent exit releases admission state and invalidates context.
       */
                        edf_scheduler.tasks[previous_id].used = false;
                        edf_scheduler.tasks[previous_id].job_active = false;
                        previous->state = ARCH_S_TASK_DEAD;
                        arch_s_trap_task_context_invalidate(&previous->context);
                } else if (service == ARCH_S_TASK_SYSCALL_BLOCK) {
                        if (rt_scheduler_set_runnable(&edf_scheduler,
                                                      previous_id, false) !=
                                    RT_SCHEDULER_OK ||
                            !wait_queue_enqueue(
                                    (ArchSWaitQueue*)(uintptr_t)frame->x[10],
                                    previous))
                                return NULL;
                        previous->state = ARCH_S_TASK_BLOCKED;
                } else {
                        previous->state = ARCH_S_TASK_READY;
                }
                if (!edf_update_releases(now))
                        return NULL;
                ArchSTask* next = edf_select_next(
                        previous_id, service == ARCH_S_TASK_SYSCALL_YIELD, now);
                if (next == NULL)
                        return NULL;
                if (next != previous && context_switch_count != UINT64_MAX)
                        ++context_switch_count;
                ArchSTrapFrame* next_frame = select_task(next);
                if (next_frame == NULL)
                        return NULL;
                schedule_measure_end(measure_start);
                return next_frame;
        }
        if (service == ARCH_S_TASK_SYSCALL_JOB_COMPLETE)
                return NULL;
        if (service == ARCH_S_TASK_SYSCALL_BLOCK) {
                ArchSWaitQueue* queue =
                        (ArchSWaitQueue*)(uintptr_t)frame->x[10];
                if (previous == idle_task ||
                    !task_stack_contains_sp(previous, frame) ||
                    !wait_queue_can_enqueue(queue, previous) ||
                    !arch_s_trap_task_context_save(&previous->context, frame))
                        return NULL;
                previous->context.frame.sepc = frame->sepc + UINT64_C(4);
                if (!wait_queue_enqueue(queue, previous))
                        return NULL;
                previous->state = ARCH_S_TASK_BLOCKED;
        } else if (service == ARCH_S_TASK_SYSCALL_YIELD) {
                if (!task_stack_contains_sp(previous, frame) ||
                    !arch_s_trap_task_context_save(&previous->context, frame))
                        return NULL;
                previous->context.frame.sepc = frame->sepc + UINT64_C(4);
                previous->state = previous == idle_task ?
                                          ARCH_S_TASK_IDLE_READY :
                                          ARCH_S_TASK_READY;
        } else {
                if (previous == idle_task)
                        return NULL;
                previous->state = ARCH_S_TASK_DEAD;
                arch_s_trap_task_context_invalidate(&previous->context);
        }

        ArchSTask* next = find_ready_after(previous);
        if (next == NULL && previous->state == ARCH_S_TASK_READY)
                next = previous;
        if (next == NULL && idle_task != NULL &&
            idle_task->state == ARCH_S_TASK_IDLE_READY)
                next = idle_task;
        if (next == NULL) {
                current_task = NULL;
                return NULL;
        }

        if (next != previous && context_switch_count != UINT64_MAX)
                ++context_switch_count;

        ArchSTrapFrame* next_frame = select_task(next);
        if (next_frame == NULL) {
                next->state = next == idle_task ? ARCH_S_TASK_IDLE_READY :
                                                  ARCH_S_TASK_READY;
                current_task = NULL;
                return NULL;
        }

        schedule_measure_end(measure_start);
        /* A yielded task resumes after EBREAK; exited tasks are never resumed. */
        return next_frame;
}
