#ifndef ZCLPOS_ARCH_S_TASK_H
#define ZCLPOS_ARCH_S_TASK_H

#include "arch/trap.h"
#include "rt_scheduler.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef void (*ArchSTaskEntry)(void* argument);

typedef struct ArchSWaitQueue ArchSWaitQueue;

typedef enum {
        ARCH_S_TASK_UNUSED = 0,
        ARCH_S_TASK_CREATED,
        ARCH_S_TASK_READY,
        ARCH_S_TASK_RUNNING,
        ARCH_S_TASK_BLOCKED,
        ARCH_S_TASK_WAITING,
        ARCH_S_TASK_IDLE_READY,
        ARCH_S_TASK_IDLE_RUNNING,
        ARCH_S_TASK_DEAD
} ArchSTaskState;

/*
 * Caller-owned, non-moving S-mode task control block. The task context is
 * embedded by value; stack storage remains caller-owned until task death.
 * This scheduler is single-hart. It supports cooperative EBREAK yield/exit and
 * optional SBI TIME-driven round-robin preemption. Configure tasks with SIE
 * disabled; enable timer preemption only after the timer backend is armed.
 */
typedef struct ArchSTask {
        ArchSTrapTaskContext context;
        uintptr_t stack_base;
        size_t stack_size;
        ArchSTaskState state;
        struct ArchSTask* next;
        /* Saturating runtime diagnostics; updated only with SIE disabled. */
        uint64_t dispatch_count;
        uint64_t runtime_ticks;
        uint64_t max_run_ticks;
        uint64_t run_start_time;
        bool run_time_valid;
        size_t scheduler_id;
        /* Number of mutexes owned; nonzero prevents exit/deadline-miss teardown. */
        size_t mutexes_held;
        /* Intrusive FIFO wait-queue linkage; NULL means not queued. */
        ArchSWaitQueue* wait_queue;
        struct ArchSTask* wait_next;
} ArchSTask;

/* Caller-owned queue; its storage must outlive every blocked waiter. */
struct ArchSWaitQueue {
        ArchSTask* head;
        ArchSTask* tail;
        size_t waiter_count;
        uint64_t magic;
};

_Static_assert(offsetof(ArchSTask, context) == 0U,
               "S-mode task context must be embedded at offset zero");
_Static_assert(_Alignof(ArchSTask) >= ARCH_S_TRAP_FRAME_ALIGNMENT,
               "S-mode task control block must preserve frame alignment");

#define ARCH_S_TASK_TRAP_MAGIC           UINT64_C(0x5a434c50) /* "ZCLP" */
#define ARCH_S_TASK_SYSCALL_YIELD        UINT64_C(0) /* a6 */
#define ARCH_S_TASK_SYSCALL_EXIT         UINT64_C(1) /* a6 */
#define ARCH_S_TASK_SYSCALL_JOB_COMPLETE UINT64_C(2) /* a6 */
#define ARCH_S_TASK_SYSCALL_BLOCK        UINT64_C(3) /* a6 */

/* Initialize caller-owned task storage with a supplied stack and entry. */
bool arch_s_task_init(ArchSTask* task, void* stack, size_t stack_size,
                      ArchSTaskEntry entry, void* argument);

/*
 * Initialize the single-hart scheduler before adding any tasks. Before start,
 * the caller must also install a valid per-hart trap stack with
 * arch_s_trap_init(); keep SIE disabled while configuring the task set.
 */
bool arch_s_scheduler_init(void);

/* Configure one implicit-deadline EDF reservation per ordinary task. */
bool arch_s_scheduler_enable_edf(uint64_t capacity_permille,
                                 uint64_t period_max);
bool arch_s_task_set_reservation(ArchSTask* task, uint64_t period,
                                 uint64_t budget);
bool arch_s_scheduler_get_reservation(const ArchSTask* task,
                                      RtReservation* reservation_out);
uint64_t arch_s_scheduler_edf_utilization_permille(void);
/* Complete the current periodic job without destroying its saved context. */
void arch_s_task_job_complete(void);

/*
 * Initialize a zero-initialized caller-owned FIFO wait queue once before
 * publishing it (for example: ArchSWaitQueue queue = {0};). Reinitialization
 * is rejected, and storage must remain alive until waiter_count returns to
 * zero.
 */
bool arch_s_wait_queue_init(ArchSWaitQueue* queue);
size_t arch_s_wait_queue_waiter_count(const ArchSWaitQueue* queue);

/*
 * Block the current ordinary task and resume here after a wake operation.
 * The call is implemented by a delegated EBREAK service. Do not block idle.
 * Protect the condition check and this call with arch_irq_save/restore to
 * avoid a lost wakeup; restore the saved interrupt state after this returns.
 * Wake-one/all make tasks READY; call arch_s_task_yield() to reschedule early.
 */
void arch_s_task_block(ArchSWaitQueue* queue);
size_t arch_s_wait_queue_wake_one(ArchSWaitQueue* queue);
size_t arch_s_wait_queue_wake_all(ArchSWaitQueue* queue);

/* Add a CREATED task before scheduler start; duplicate insertion is rejected.
 */
bool arch_s_scheduler_add_task(ArchSTask* task);

/* Optional idle task; it is selected only when no ordinary task is READY. */
bool arch_s_scheduler_set_idle_task(ArchSTask* task);

/* Select and mark the first task RUNNING; useful for boot integration/tests. */
ArchSTrapFrame* arch_s_scheduler_first_frame(void);
/* Return the current ordinary task, or NULL outside task context/while idle. */
ArchSTask* arch_s_scheduler_current_task(void);

/* Enable SPIE in every task frame after the S-mode timer is initialized. */
bool arch_s_scheduler_enable_timer_preemption(void);

/* Number of timer interrupts that switched to a different task. */
uint64_t arch_s_scheduler_preemption_count(void);
/* Distinct-task switches caused by timer, yield, or exit dispatch. */
uint64_t arch_s_scheduler_context_switch_count(void);
/* Maximum measured C scheduler-decision duration in timebase ticks. */
uint64_t arch_s_scheduler_max_decision_ticks(void);
uint64_t arch_s_scheduler_total_decision_ticks(void);
uint64_t arch_s_scheduler_decision_count(void);

/* Enter the first task through the common S-mode sret restore path. */
_Noreturn void arch_s_scheduler_start(void);

/* Voluntary yield via delegated breakpoint; SBI ECALL remains reserved. */
void arch_s_task_yield(void);

/* Installed as the initial task's ra; task return is treated as task exit. */
_Noreturn void arch_s_task_exit_trampoline(void);

#endif
