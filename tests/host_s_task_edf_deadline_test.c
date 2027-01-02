#include "arch/s_task.h"
#include "arch/s_sync.h"
#include "arch/s_timer.h"

#include <stdio.h>
#include <stdlib.h>

_Noreturn void arch_s_trap_start_first_task(ArchSTrapFrame* frame)
{
        (void)frame;
        abort();
}

static _Alignas(16) unsigned char task_stack[1024];
static _Alignas(16) unsigned char idle_stack[1024];
static ArchSTask task;
static ArchSTask idle_task;
static ArchSMutex mutex;
static uint64_t mock_time = UINT64_C(1000);
static uint64_t mock_deadline;
static bool timer_armed;

bool arch_s_timer_is_armed(void)
{
        return timer_armed;
}

bool arch_s_timer_set_deadline(uint64_t deadline)
{
        if (!timer_armed || deadline <= mock_time)
                return false;
        mock_deadline = deadline;
        return true;
}

bool arch_s_timer_handle_interrupt(void)
{
        if (!timer_armed || mock_deadline <= mock_time)
                return false;
        mock_time = mock_deadline;
        return true;
}

bool arch_s_timer_read_time(uint64_t* value)
{
        if (value == NULL)
                return false;
        *value = mock_time;
        return true;
}

bool arch_s_timer_stop(void)
{
        timer_armed = false;
        return true;
}

uint64_t arch_s_timer_ticks(void)
{
        return 1U;
}

static void task_entry(void* argument)
{
        (void)argument;
}

int main(void)
{
        if (!arch_s_scheduler_init() ||
            !arch_s_task_init(&task, task_stack, sizeof(task_stack), task_entry,
                              NULL) ||
            !arch_s_task_init(&idle_task, idle_stack, sizeof(idle_stack),
                              task_entry, NULL) ||
            !arch_s_scheduler_add_task(&task) ||
            !arch_s_scheduler_set_idle_task(&idle_task) ||
            !arch_s_scheduler_enable_edf(UINT64_C(1000), UINT64_C(1000)) ||
            !arch_s_task_set_reservation(&task, UINT64_C(1000), UINT64_C(1000)))
                return 1;
        timer_armed = true;
        if (!arch_s_scheduler_enable_timer_preemption() ||
            arch_s_scheduler_first_frame() != &task.context.frame ||
            mock_deadline != UINT64_C(2000) || !arch_s_mutex_init(&mutex) ||
            !arch_s_mutex_try_lock(&mutex) || task.mutexes_held != 1U)
                return 2;

        _Alignas(ARCH_S_TRAP_FRAME_ALIGNMENT) ArchSTrapFrame frame = { 0 };
        frame.scause = ARCH_S_TRAP_INTERRUPT_BIT | UINT64_C(5);
        frame.sepc = UINT64_C(0x4000);
        frame.sstatus = ARCH_S_STATUS_SPP | ARCH_S_STATUS_SPIE;
        frame.x[2] = (uint64_t)(uintptr_t)(task_stack + 512U);
        /* A deadline miss while owning a mutex must fail-stop before teardown. */
        if (s_trap_handler(&frame) != NULL ||
            task.state != ARCH_S_TASK_RUNNING || !task.context.valid ||
            arch_s_mutex_owner(&mutex) != &task || task.mutexes_held != 1U)
                return 3;

        RtReservation reservation = { 0 };
        if (!arch_s_scheduler_get_reservation(&task, &reservation) ||
            reservation.deadline_misses != 1U ||
            reservation.budget_exhaustions != 1U)
                return 4;

        puts("HOST S-TASK EDF DEADLINE TEST: PASS running-at-deadline=PASS held-mutex-deadline-fail-stop=PASS fail-stop-accounting=PASS");
        return 0;
}
