#include "arch/s_sync.h"
#include "arch/s_timer.h"

#include <stdio.h>
#include <stdlib.h>

_Noreturn void arch_s_trap_start_first_task(ArchSTrapFrame* frame)
{
        (void)frame;
        abort();
}

static _Alignas(16) unsigned char stack_a[1024];
static _Alignas(16) unsigned char stack_b[1024];
static _Alignas(16) unsigned char stack_idle[1024];
static ArchSTask task_a;
static ArchSTask task_b;
static ArchSTask task_idle;
static ArchSSemaphore semaphore;
static ArchSSemaphore overflow_semaphore;
static ArchSMutex mutex;

bool arch_s_timer_set_deadline(uint64_t deadline)
{
        return deadline != 0U;
}

bool arch_s_timer_is_armed(void)
{
        return false;
}

bool arch_s_timer_handle_interrupt(void)
{
        return false;
}

bool arch_s_timer_stop(void)
{
        return false;
}

bool arch_s_timer_read_time(uint64_t* value)
{
        (void)value;
        return false;
}

uint64_t arch_s_timer_ticks(void)
{
        return 0U;
}

static void task_entry(void* argument)
{
        (void)argument;
}

static ArchSTrapFrame make_service_frame(uint64_t service, uint64_t pc,
                                         uintptr_t sp)
{
        _Alignas(ARCH_S_TRAP_FRAME_ALIGNMENT) ArchSTrapFrame frame = { 0 };
        frame.scause = UINT64_C(3);
        frame.sepc = pc;
        frame.sstatus = ARCH_S_INITIAL_STATUS;
        frame.x[2] = (uint64_t)sp;
        frame.x[16] = service;
        frame.x[17] = ARCH_S_TASK_TRAP_MAGIC;
        return frame;
}

static bool block_current_on(ArchSWaitQueue* queue, uint64_t pc,
                             uintptr_t stack_pointer,
                             ArchSTrapFrame** next_frame)
{
        ArchSTrapFrame frame = make_service_frame(ARCH_S_TASK_SYSCALL_BLOCK, pc,
                                                  stack_pointer);
        frame.x[10] = (uint64_t)(uintptr_t)queue;
        *next_frame = s_trap_handler(&frame);
        return *next_frame != NULL;
}

int main(void)
{
        if (!arch_s_scheduler_init() ||
            !arch_s_task_init(&task_a, stack_a, sizeof(stack_a), task_entry,
                              NULL) ||
            !arch_s_task_init(&task_b, stack_b, sizeof(stack_b), task_entry,
                              NULL) ||
            !arch_s_task_init(&task_idle, stack_idle, sizeof(stack_idle),
                              task_entry, NULL) ||
            !arch_s_scheduler_add_task(&task_a) ||
            !arch_s_scheduler_add_task(&task_b) ||
            !arch_s_scheduler_set_idle_task(&task_idle))
                return 1;

        if (arch_s_scheduler_first_frame() != &task_a.context.frame ||
            arch_s_scheduler_current_task() != &task_a)
                return 2;

        if (!arch_s_semaphore_init(&semaphore, 2U) ||
            !arch_s_semaphore_try_wait(&semaphore) ||
            !arch_s_semaphore_try_wait(&semaphore) ||
            arch_s_semaphore_try_wait(&semaphore) ||
            !arch_s_semaphore_post(&semaphore) ||
            !arch_s_semaphore_try_wait(&semaphore) ||
            arch_s_semaphore_try_wait(&semaphore) ||
            !arch_s_semaphore_init(&overflow_semaphore, SIZE_MAX) ||
            arch_s_semaphore_post(&overflow_semaphore) ||
            !arch_s_semaphore_try_wait(&overflow_semaphore))
                return 3;

        /* A blocks on the semaphore; B posts and wakes exactly one waiter. */
        ArchSTrapFrame* next_frame = NULL;
        if (!block_current_on(&semaphore.waiters, UINT64_C(0x1000),
                              (uintptr_t)(stack_a + 512U), &next_frame) ||
            next_frame != &task_b.context.frame ||
            task_a.state != ARCH_S_TASK_BLOCKED ||
            arch_s_semaphore_waiter_count(&semaphore) != 1U ||
            arch_s_semaphore_init(&semaphore, 99U) ||
            arch_s_semaphore_waiter_count(&semaphore) != 1U ||
            task_a.state != ARCH_S_TASK_BLOCKED ||
            arch_s_scheduler_current_task() != &task_b)
                return 4;
        if (!arch_s_semaphore_post(&semaphore) ||
            task_a.state != ARCH_S_TASK_READY ||
            arch_s_semaphore_waiter_count(&semaphore) != 0U ||
            !arch_s_semaphore_try_wait(&semaphore) ||
            arch_s_semaphore_try_wait(&semaphore))
                return 5;

        /* Return to A, then exercise mutex ownership and recursive rejection. */
        ArchSTrapFrame frame = make_service_frame(ARCH_S_TASK_SYSCALL_YIELD,
                                                  UINT64_C(0x2000),
                                                  (uintptr_t)(stack_b + 512U));
        if (s_trap_handler(&frame) != &task_a.context.frame ||
            arch_s_scheduler_current_task() != &task_a)
                return 6;
        if (!arch_s_mutex_init(&mutex) || !arch_s_mutex_try_lock(&mutex) ||
            arch_s_mutex_owner(&mutex) != &task_a ||
            arch_s_mutex_try_lock(&mutex))
                return 7;

        /* B attempts to acquire the held mutex and is queued; A unlocks it. */
        frame = make_service_frame(ARCH_S_TASK_SYSCALL_YIELD, UINT64_C(0x3000),
                                   (uintptr_t)(stack_a + 512U));
        if (s_trap_handler(&frame) != &task_b.context.frame ||
            arch_s_scheduler_current_task() != &task_b)
                return 8;
        next_frame = NULL;
        if (!block_current_on(&mutex.waiters, UINT64_C(0x4000),
                              (uintptr_t)(stack_b + 512U), &next_frame) ||
            next_frame != &task_a.context.frame ||
            task_b.state != ARCH_S_TASK_BLOCKED ||
            arch_s_mutex_waiter_count(&mutex) != 1U ||
            arch_s_mutex_init(&mutex) ||
            arch_s_mutex_owner(&mutex) != &task_a ||
            arch_s_mutex_waiter_count(&mutex) != 1U)
                return 9;
        if (!arch_s_mutex_unlock(&mutex) ||
            arch_s_mutex_owner(&mutex) != NULL ||
            task_b.state != ARCH_S_TASK_READY ||
            arch_s_mutex_waiter_count(&mutex) != 0U)
                return 10;

        /* A may reacquire before B is dispatched; B then retries after wake. */
        if (!arch_s_mutex_try_lock(&mutex) || !arch_s_mutex_unlock(&mutex) ||
            arch_s_mutex_unlock(&mutex))
                return 11;
        frame = make_service_frame(ARCH_S_TASK_SYSCALL_YIELD, UINT64_C(0x5000),
                                   (uintptr_t)(stack_a + 512U));
        if (s_trap_handler(&frame) != &task_b.context.frame ||
            arch_s_scheduler_current_task() != &task_b ||
            !arch_s_mutex_try_lock(&mutex) ||
            arch_s_mutex_owner(&mutex) != &task_b ||
            !arch_s_mutex_unlock(&mutex) ||
            arch_s_mutex_owner(&mutex) != NULL || task_b.mutexes_held != 0U ||
            arch_s_mutex_init(&mutex))
                return 12;

        /* Exiting while owning a mutex must fail-stop, not leave a dead owner. */
        if (!arch_s_mutex_try_lock(&mutex) || task_b.mutexes_held != 1U)
                return 13;
        frame = make_service_frame(ARCH_S_TASK_SYSCALL_EXIT, UINT64_C(0x6000),
                                   (uintptr_t)(stack_b + 512U));
        if (s_trap_handler(&frame) != NULL ||
            task_b.state != ARCH_S_TASK_RUNNING ||
            arch_s_mutex_owner(&mutex) != &task_b || task_b.mutexes_held != 1U)
                return 14;

        puts("HOST S-SYNC TEST: PASS semaphore-count=PASS semaphore-wake=PASS semaphore-reinit-rejected=PASS mutex-owner=PASS mutex-wake=PASS mutex-reinit-rejected=PASS held-mutex-exit-fail-stop=PASS");
        return 0;
}
